#include <stdlib.h>
#include <string.h>

#include "model/codegen/ast/internal.h"

static bool cxpr_model_c_contains_static_array(
    const cxpr_model_compiled* program,
    const cxpr_expr_ast* ast,
    unsigned depth) {
    const cxpr_expr_ast* collection;
    if (!program || !ast || depth > 32u) return false;
    collection = cxpr_model_c_static_collection(program, ast, depth);
    if (!collection) return false;
    if (cxpr_expr_ast_kind_of(collection) == CXPR_NODE_ARRAY) return true;
    if (cxpr_expr_ast_kind_of(collection) != CXPR_NODE_RECORD) return false;
    for (size_t i = 0u; i < cxpr_expr_ast_record_field_count(collection); ++i)
        if (cxpr_model_c_contains_static_array(
                program, cxpr_expr_ast_record_field_value(collection, i), depth + 1u))
            return true;
    return false;
}

static bool cxpr_model_c_is_direct_alias(const cxpr_expr_ast* ast) {
    const cxpr_expr_ast_kind kind = cxpr_expr_ast_kind_of(ast);
    return kind == CXPR_NODE_FIELD_ACCESS;
}

static bool cxpr_model_c_output_alias_can_inline(
    const cxpr_model_compiled* program, size_t binding_index) {
    const cxpr_model_compiled_binding* binding;
    bool is_output = false;
    if (!program || binding_index >= program->binding_count) return false;
    binding = &program->bindings[binding_index];
    if (binding->kind == CXPR_MODEL_BINDING_STATE_UPDATE ||
        !cxpr_model_c_is_direct_alias(binding->ast)) return false;
    {
        const char* object = cxpr_expr_ast_field_object(binding->ast);
        for (size_t i = 0u; object && i < program->binding_count; ++i) {
            const cxpr_expr_ast* source = program->bindings[i].ast;
            if (!cxpr_model_names_match(program->bindings[i].name, object) ||
                !source || cxpr_expr_ast_kind_of(source) != CXPR_NODE_RECORD)
                continue;
            for (size_t field_i = 0u;
                 field_i < cxpr_expr_ast_record_field_count(source); ++field_i) {
                if (cxpr_expr_ast_kind_of(
                        cxpr_expr_ast_record_field_value(source, field_i)) ==
                    CXPR_NODE_INDEX) return false;
            }
        }
    }
    for (size_t i = 0u; i < program->fused_output_count; ++i) {
        if (cxpr_model_names_match(program->fused_outputs[i].name, binding->name)) {
            is_output = true;
            break;
        }
    }
    if (!is_output) return false;
    for (size_t i = 0u; i < program->history_spec_count; ++i) {
        if (cxpr_model_names_match(program->history_specs[i].name, binding->name))
            return false;
    }
    for (size_t i = 0u; i < program->binding_count; ++i) {
        if (i != binding_index && program->bindings[i].ast &&
            cxpr_expr_ast_contains_reference(
                program->bindings[i].ast, binding->name)) return false;
    }
    return true;
}

/** Count model-visible external views separately from scalar ABI inputs. */
static size_t cxpr_model_c_view_count(
    const cxpr_model_compiled* program) {
    size_t count = 0u;
    if (!program) return 0u;
    for (size_t i = 0u; i < cxpr_model_compiled_input_count(program); ++i)
        if (cxpr_model_compiled_input_view_requirement(
                program, i, NULL, NULL, NULL)) ++count;
    return count;
}

static bool cxpr_model_c_emit_record_leaves(
    cxpr_model_c_buf* b,
    const cxpr_model_compiled* program,
    const cxpr_expr_ast* root_record,
    const cxpr_expr_ast* record,
    const char* root_name,
    const char* relative_prefix,
    const cxpr_c_target* target,
    cxpr_error* err) {
    for (size_t i = 0u; i < cxpr_expr_ast_record_field_count(record); ++i) {
        const char* field = cxpr_expr_ast_record_field_name(record, i);
        const cxpr_expr_ast* value = cxpr_expr_ast_record_field_value(record, i);
        char relative[512];
        char qualified[768];
        char* safe_name;
        char* expression;
        int relative_len = relative_prefix && relative_prefix[0]
            ? snprintf(relative, sizeof(relative), "%s.%s", relative_prefix, field)
            : snprintf(relative, sizeof(relative), "%s", field);
        if (relative_len < 0 || (size_t)relative_len >= sizeof(relative)) return false;
        if (cxpr_expr_ast_kind_of(value) == CXPR_NODE_RECORD) {
            if (!cxpr_model_c_emit_record_leaves(
                    b, program, root_record, value, root_name, relative, target, err)) {
                return false;
            }
            continue;
        }
        if (snprintf(qualified, sizeof(qualified), "%s.%s", root_name, relative) < 0) {
            return false;
        }
        safe_name = cxpr_model_c_safe_name(qualified);
        expression = cxpr_model_ast_field_expr_to_c(
            program, root_record, relative, target, err, 0u);
        if (!safe_name || !expression) {
            free(safe_name);
            free(expression);
            return false;
        }
        /* A nested output alias may flatten to the same C name as its source
         * binding (for example `stab.enabled = stab_enabled`). Reuse that
         * binding instead of emitting a self-referential redeclaration. */
        if (strcmp(safe_name, expression) != 0) {
            cxpr_model_c_printf(b, "    const double %s = (double)(%s);\n",
                                safe_name, expression);
        }
        free(safe_name);
        free(expression);
    }
    return !b->oom;
}

bool cxpr_model_compiled_generate_c_ast(const cxpr_model_compiled* program,
                                               const char* qualifiers,
                                               const char* function_name,
                                               const double* literal_param_values,
                                               size_t literal_param_count,
                                               const size_t* output_indices,
                                               size_t selected_output_count,
                                               char** out_source,
                                               cxpr_error* err) {
    cxpr_model_c_buf b = {0};
    char* safe_name = NULL;
    char** state_next_names = NULL;
    bool* needed_bindings = NULL;
    bool* skip_bindings = NULL;
    char** cse_names = NULL;
    cxpr_model_window_plan window_plan = {0};
    cxpr_model_ast_c_target ast_target_data = {0};
    cxpr_c_target ast_target = {0};
    size_t child_call_capacity = 0u;
    cxpr_model_local_cse local_cse = {0};
    bool typed_resample = false;
    const size_t view_count = cxpr_model_c_view_count(program);

    if (out_source) *out_source = NULL;
    if (!program || !program->has_fused_layout || !function_name || !out_source) return false;
    ast_target_data.program = program;
    ast_target_data.local_declarations = &b;
    ast_target_data.local_cse = &local_cse;
    ast_target_data.function_prefix = function_name;
    ast_target_data.literal_param_values = literal_param_values;
    ast_target_data.literal_param_count = literal_param_count;
    ast_target_data.inline_defined_functions =
        qualifiers && strstr(qualifiers, "__device__") != NULL;
    for (size_t i = 0u; i < program->resample_requirement_count; ++i) {
        if (program->resample_requirements[i].result_kind == CXPR_MODEL_RESULT_INT64) {
            typed_resample = true;
            break;
        }
    }
    ast_target.api_version = CXPR_C_TARGET_API_VERSION;
    ast_target.emit_leaf_at_offset = cxpr_model_ast_c_emit_leaf;
    ast_target.emit_call_at_offset = cxpr_model_ast_c_emit_call;
    ast_target.emit_lookback_at_offset = cxpr_model_ast_c_emit_lookback;
    ast_target.userdata = &ast_target_data;
    state_next_names = (char**)calloc(program->fused_slot_count ? program->fused_slot_count : 1u,
                                      sizeof(char*));
    if (!state_next_names && program->fused_slot_count > 0u) {
        cxpr_model_set_error(err, CXPR_ERR_OUT_OF_MEMORY, "Out of memory", 0, 0);
        return false;
    }
    needed_bindings = (bool*)calloc(program->binding_count ? program->binding_count : 1u,
                                    sizeof(bool));
    if (!needed_bindings && program->binding_count > 0u) {
        cxpr_model_set_error(err, CXPR_ERR_OUT_OF_MEMORY, "Out of memory", 0, 0);
        free(state_next_names);
        return false;
    }
    skip_bindings = (bool*)calloc(program->binding_count ? program->binding_count : 1u,
                                  sizeof(bool));
    if (!skip_bindings && program->binding_count > 0u) {
        cxpr_model_set_error(err, CXPR_ERR_OUT_OF_MEMORY, "Out of memory", 0, 0);
        free(needed_bindings);
        free(state_next_names);
        return false;
    }
    cse_names = (char**)calloc(program->binding_count ? program->binding_count : 1u,
                               sizeof(char*));
    if (!cse_names && program->binding_count > 0u) {
        cxpr_model_set_error(err, CXPR_ERR_OUT_OF_MEMORY, "Out of memory", 0, 0);
        free(skip_bindings);
        free(needed_bindings);
        free(state_next_names);
        return false;
    }
    if (program->resample_requirement_count) {
        ast_target_data.resample_history = calloc(
            program->resample_requirement_count, sizeof(*ast_target_data.resample_history));
        if (!ast_target_data.resample_history) goto oom;
    }
    if (!cxpr_model_compiled_mark_required_bindings(
            program,
            output_indices,
            output_indices ? selected_output_count : 0u,
            output_indices ? false : true,
            true,
            true,
            needed_bindings,
            err)) {
        goto fail;
    }
    /*
     * The AST backend emits identifier references between canonical bindings.
     * Keep every binding materialized: imported producer fields, history
     * captures and selected outputs can retain such references even when the
     * fused-slot dependency walk cannot see through their lowered form.
     */
    for (size_t i = 0u; i < program->binding_count; ++i) {
        needed_bindings[i] = true;
        if (cxpr_model_c_output_alias_can_inline(program, i))
            skip_bindings[i] = true;
        if (!cxpr_model_collect_resample_cse(
                &ast_target_data, program->bindings[i].ast, 0u)) goto oom;
    }
    if (!cxpr_model_window_plan_build(program, &window_plan, err)) goto fail;
    for (size_t i = 0u; i < program->binding_count; ++i) {
        if (!needed_bindings[i]) continue;
        if (!cxpr_model_c_collect_child_calls_from_ast(
                program,
                program->bindings[i].ast,
                &ast_target_data.child_call_keys,
                &ast_target_data.child_call_child_indices,
                &ast_target_data.child_call_count,
                &child_call_capacity,
                err)) {
            goto fail;
        }
    }
    for (size_t i = 0u; i < program->history_spec_count; ++i) {
        if (!cxpr_model_c_collect_child_calls_from_ast(
                program,
                program->history_specs[i].target,
                &ast_target_data.child_call_keys,
                &ast_target_data.child_call_child_indices,
                &ast_target_data.child_call_count,
                &child_call_capacity,
                err)) {
            goto fail;
        }
    }
    cxpr_model_c_emit_common_helpers(&b);
    if (view_count > 0u)
        cxpr_model_c_puts(&b, "#include <cxpr/view.h>\n\n");
    if (program->resample_requirement_count > 0u) {
        if (typed_resample) cxpr_model_c_puts(&b,
            "#ifndef CXPR_TYPED_RESAMPLE_VIEW_DEFINED\n"
            "#define CXPR_TYPED_RESAMPLE_VIEW_DEFINED 1\n"
            "typedef struct cxpr_typed_resample_view { const double* number_values; const int64_t* int64_values; const size_t* alignment; size_t value_count; size_t primary_count; cxpr_value_type value_type; } cxpr_typed_resample_view;\n"
            "#endif\n\n");
        else cxpr_model_c_puts(&b,
            "#ifndef CXPR_RESAMPLE_VIEW_ABI_VERSION\n#define CXPR_RESAMPLE_VIEW_ABI_VERSION 1u\n#endif\n"
            "#ifndef CXPR_RESAMPLE_VIEW_VALUE_TYPE\n#define CXPR_RESAMPLE_VIEW_VALUE_TYPE 1u /* numeric double */\n#endif\n"
            "#ifndef CXPR_RESAMPLE_ALIGNMENT_MISSING\n#define CXPR_RESAMPLE_ALIGNMENT_MISSING ((size_t)-1)\n#endif\n"
            "#ifndef CXPR_RESAMPLE_VIEW_DEFINED\n"
            "#define CXPR_RESAMPLE_VIEW_DEFINED 1\n"
            "typedef struct cxpr_resample_view { const double* values; const size_t* alignment; size_t value_count; size_t primary_count; } cxpr_resample_view;\n"
            "#endif\n\n");
    }
    safe_name = cxpr_model_c_safe_name(function_name);
    if (!safe_name) {
        cxpr_model_set_error(err, CXPR_ERR_OUT_OF_MEMORY, "Out of memory", 0, 0);
        goto fail;
    }
    cxpr_model_c_printf(&b, "typedef struct %s_state %s_state;\n\n", safe_name, safe_name);
    if (!cxpr_model_c_emit_child_model_helpers(
            program,
            function_name,
            ast_target_data.child_call_child_indices,
            ast_target_data.child_call_count,
            &b,
            err)) {
        goto fail;
    }
    if (!ast_target_data.inline_defined_functions &&
        !cxpr_model_c_emit_defined_functions_ast(program, function_name, &b, err)) goto fail;
    if (!cxpr_model_c_emit_state_typedefs(
            &b, program, &window_plan, safe_name, err)) {
        goto fail;
    }
    if (!cxpr_model_c_emit_runtime_state_typedef(
            &b,
            program,
            &window_plan,
            safe_name,
            ast_target_data.child_call_child_indices,
            ast_target_data.child_call_count,
            err)) {
        goto fail;
    }
    if (!cxpr_model_c_emit_slot_init_function(
            &b, program, &window_plan, qualifiers, safe_name, err)) {
        goto fail;
    }
    cxpr_model_c_printf(&b, "/* Source model tick: %s */\n", function_name);
    if (qualifiers && qualifiers[0]) cxpr_model_c_printf(&b, "%s ", qualifiers);
    if (program->resample_requirement_count > 0u) {
        cxpr_model_c_printf(
            &b,
            "void %s(%s_state* restrict _cx_state, const cxpr_value* restrict _cx_inputs, const cxpr_value* restrict _cx_params, cxpr_value* restrict _cx_outputs, const %s* restrict _cx_resample_views, size_t _cx_primary_cursor) {\n",
            safe_name, safe_name,
            typed_resample ? "cxpr_typed_resample_view" : "cxpr_resample_view");
    } else if (view_count > 0u) {
        cxpr_model_c_printf(
            &b,
            "void %s(%s_state* restrict _cx_state, const cxpr_value* restrict _cx_inputs, const cxpr_value* restrict _cx_params, cxpr_value* restrict _cx_outputs, const cxpr_view_table* restrict _cx_views) {\n",
            safe_name, safe_name);
    } else {
        cxpr_model_c_printf(
            &b,
            "void %s(%s_state* restrict _cx_state, const cxpr_value* restrict _cx_inputs, const cxpr_value* restrict _cx_params, cxpr_value* restrict _cx_outputs) {\n",
            safe_name, safe_name);
    }

    {
        size_t init_sentinel = 0u;
        if (cxpr_model_c_init_sentinel_slot(program, &window_plan, &init_sentinel)) {
            (void)init_sentinel;
            cxpr_model_c_printf(
                &b,
                "    if (CXPR_UNLIKELY(_cx_state->init == 0u)) %s_init_state(_cx_state);\n",
                safe_name);
        }
    }
    {
    size_t scalar_input_index = 0u;
    for (size_t i = 0u; i < program->fused_input_count; ++i) {
        char* name = cxpr_model_c_prefixed_name("_cx_input_", program->fused_inputs[i].name);
        if (cxpr_model_compiled_input_view_requirement(
                program, i, NULL, NULL, NULL)) {
            free(name);
            continue;
        }
        if (!name) goto oom;
        cxpr_model_c_printf(&b, "    const %s _cx_input_%zu = _cx_inputs[%zu].%s;\n",
            program->fused_inputs[i].result_kind == CXPR_MODEL_RESULT_BOOL ? "bool" :
            program->fused_inputs[i].result_kind == CXPR_MODEL_RESULT_INT64 ? "int64_t" : "double",
            i, scalar_input_index,
            program->fused_inputs[i].result_kind == CXPR_MODEL_RESULT_BOOL ? "b" :
            program->fused_inputs[i].result_kind == CXPR_MODEL_RESULT_INT64 ? "i64" : "d");
        cxpr_model_c_printf(&b, "    (void)_cx_input_%zu;\n", i);
        ++scalar_input_index;
        free(name);
    }
    }
    if (!literal_param_values || literal_param_count < program->constant_count) {
        for (size_t i = 0u; i < program->constant_count; ++i) {
            const cxpr_model_compiled_binding* param = &program->constants[i];
            char min_raw[64];
            char max_raw[64];
            cxpr_model_c_format_double(min_raw, sizeof(min_raw), param->min_value);
            cxpr_model_c_format_double(max_raw, sizeof(max_raw), param->max_value);
            if (param->result_kind == CXPR_MODEL_RESULT_INT64) {
                cxpr_model_c_printf(&b, "    const int64_t _cx_param_%zu = _cx_params[%zu].i64;\n", i, i);
            } else if (param->result_kind == CXPR_MODEL_RESULT_BOOL) {
                cxpr_model_c_printf(&b, "    const bool _cx_param_%zu = _cx_params[%zu].b;\n", i, i);
            } else if (param->has_min_value && param->has_max_value) {
                cxpr_model_c_printf(
                    &b,
                    "    const double _cx_param_%zu = isfinite(_cx_params[%zu].d) ? "
                    "fmax(%s, fmin(%s, _cx_params[%zu].d)) : _cx_params[%zu].d;\n",
                    i, i, min_raw, max_raw, i, i);
            } else if (param->has_min_value) {
                cxpr_model_c_printf(
                    &b,
                    "    const double _cx_param_%zu = isfinite(_cx_params[%zu].d) ? "
                    "fmax(%s, _cx_params[%zu].d) : _cx_params[%zu].d;\n",
                    i, i, min_raw, i, i);
            } else if (param->has_max_value) {
                cxpr_model_c_printf(
                    &b,
                    "    const double _cx_param_%zu = isfinite(_cx_params[%zu].d) ? "
                    "fmin(%s, _cx_params[%zu].d) : _cx_params[%zu].d;\n",
                    i, i, max_raw, i, i);
            } else {
                cxpr_model_c_printf(
                    &b,
                    "    const double _cx_param_%zu = _cx_params[%zu].d;\n", i, i);
            }
        }
    }
    for (size_t i = 0u; i < program->state_default_count; ++i) {
        if (program->state_defaults[i].declared_type == CXPR_MODEL_DECL_BUFFER) continue;
        char* name = cxpr_model_c_prefixed_name("_cx_state_", program->state_defaults[i].name);
        char* field_name = cxpr_model_c_prefixed_name("state_", program->state_defaults[i].name);
        if (!name || !field_name) {
            free(name);
            free(field_name);
            goto fail;
        }
        cxpr_model_c_printf(&b, "    const %s %s = _cx_state->%s;\n",
            program->state_defaults[i].result_kind == CXPR_MODEL_RESULT_BOOL ? "bool" :
            program->state_defaults[i].result_kind == CXPR_MODEL_RESULT_INT64 ? "int64_t" : "double",
            name, field_name);
        free(name);
        free(field_name);
    }
    for (size_t i = 0u; i < program->history_spec_count; ++i) {
        size_t depth = program->history_specs[i].depth;
        size_t capacity = cxpr_model_c_history_capacity(depth);
        if (depth == 0u) continue;
        if (capacity > 1u && !cxpr_model_c_history_use_shift(depth)) {
            cxpr_model_c_printf(&b, "    const size_t _cx_history_next_%zu = (size_t)_cx_state->history_%zu.next;\n",
                                i, i);
        }
    }
    for (size_t i = 0u; i < ast_target_data.resample_cse_count; ++i) {
        const cxpr_model_resample_cse* cse = &ast_target_data.resample_cse[i];
        const bool int64_value = program->resample_requirements[cse->slot].result_kind ==
                                 CXPR_MODEL_RESULT_INT64;
        const char* values_field = typed_resample
            ? (int64_value ? "int64_values" : "number_values") : "values";
        if (cse->uses < 2u) continue;
        cxpr_model_c_printf(&b,
            "    const size_t _cx_resample_cursor_%zu_%u = (_cx_primary_cursor < _cx_resample_views[%zu].primary_count && _cx_resample_views[%zu].alignment) ? _cx_resample_views[%zu].alignment[_cx_primary_cursor] : (size_t)-1;\n",
            cse->slot, cse->lookback, cse->slot, cse->slot, cse->slot);
        if (cse->lookback == 0u) {
            cxpr_model_c_printf(&b,
                "    const %s _cx_resample_value_%zu_0 = (_cx_resample_views[%zu].%s && _cx_resample_cursor_%zu_0 < _cx_resample_views[%zu].value_count) ? _cx_resample_views[%zu].%s[_cx_resample_cursor_%zu_0] : %s;\n",
                int64_value ? "int64_t" : "double", cse->slot, cse->slot,
                values_field, cse->slot, cse->slot, cse->slot, values_field,
                cse->slot, int64_value ? "INT64_C(0)" : "NAN");
        } else {
            cxpr_model_c_printf(&b,
                "    const %s _cx_resample_value_%zu_%u = (_cx_resample_views[%zu].%s && _cx_resample_cursor_%zu_%u >= %uu && _cx_resample_cursor_%zu_%u - %uu < _cx_resample_views[%zu].value_count) ? _cx_resample_views[%zu].%s[_cx_resample_cursor_%zu_%u - %uu] : %s;\n",
                int64_value ? "int64_t" : "double", cse->slot, cse->lookback,
                cse->slot, values_field,
                cse->slot, cse->lookback, cse->lookback,
                cse->slot, cse->lookback, cse->lookback,
                cse->slot, cse->slot, values_field, cse->slot, cse->lookback,
                cse->lookback, int64_value ? "INT64_C(0)" : "NAN");
        }
    }
    for (size_t i = 0u; i < ast_target_data.child_call_count; ++i) {
        cxpr_model_c_printf(&b, "    _cx_state->child_call_%zu_initialized = 0u;\n", i);
    }
    if (program->invalid_input_guard) {
        size_t guard_index = (size_t)-1;
        char* guard_expr;
        char* guard_name;
        size_t emitted_output_count =
            output_indices ? selected_output_count : program->fused_output_count;
        for (size_t i = 0u; i < program->binding_count; ++i) {
            if (program->bindings[i].kind != CXPR_MODEL_BINDING_STATE_UPDATE &&
                cxpr_model_names_match(
                    program->bindings[i].name, program->invalid_input_guard)) {
                guard_index = i;
                break;
            }
        }
        if (guard_index == (size_t)-1) {
            cxpr_model_set_error(
                err, CXPR_ERR_SYNTAX,
                "Model invalid_input_guard references unknown binding", 0, 0);
            goto fail;
        }
        guard_expr = cxpr_expr_ast_to_c(
            program->bindings[guard_index].ast, &ast_target, err);
        guard_name = cxpr_model_c_safe_name(program->invalid_input_guard);
        if (!guard_expr || !guard_name) {
            free(guard_expr);
            free(guard_name);
            goto fail;
        }
        cxpr_model_c_emit_source_comment(
            &b, ".cxpr guard", program->bindings[guard_index].source);
        cxpr_model_c_printf(&b, "    const bool %s =\n", guard_name);
        for (size_t i = 0u; i < program->fused_input_count; ++i) {
            cxpr_model_c_printf(
                &b, "        isfinite(_cx_input_%zu) &&\n", i);
        }
        for (size_t i = 0u; i < program->constant_count; ++i) {
            cxpr_model_c_printf(
                &b, "        isfinite(_cx_param_%zu) &&\n", i);
        }
        if (cxpr_expr_ast_kind_of(program->bindings[guard_index].ast) == CXPR_NODE_BOOL &&
            cxpr_expr_ast_bool_value(program->bindings[guard_index].ast)) {
            cxpr_model_c_puts(&b, "        true;\n");
        } else {
            cxpr_model_c_printf(&b, "        ((%s) != 0);\n", guard_expr);
        }
        cxpr_model_c_printf(&b, "    if (CXPR_UNLIKELY(!%s)) {\n", guard_name);
        for (size_t i = 0u; i < emitted_output_count; ++i) {
            cxpr_model_c_printf(&b, "        _cx_outputs[%zu] = cxpr_num(NAN);\n", i);
        }
        cxpr_model_c_puts(&b, "        return;\n    }\n");
        skip_bindings[guard_index] = true;
        free(guard_expr);
        free(guard_name);
    }
    for (size_t i = 0u; i < program->binding_count; ++i) {
        char* expr;
        char* name;
        bool owns_name = false;
        if (!needed_bindings[i] || skip_bindings[i]) continue;
        if (cxpr_expr_ast_kind_of(program->bindings[i].ast) == CXPR_NODE_ARRAY)
            continue;
        if (cxpr_expr_ast_kind_of(program->bindings[i].ast) == CXPR_NODE_RECORD) {
            if (cxpr_model_c_contains_static_array(
                    program, program->bindings[i].ast, 0u)) continue;
            bool static_view = cxpr_expr_ast_record_field_count(
                                   program->bindings[i].ast) > 0u;
            for (size_t field_i = 0u;
                 static_view && field_i < cxpr_expr_ast_record_field_count(
                     program->bindings[i].ast); ++field_i) {
                const cxpr_expr_ast* field = cxpr_model_c_static_collection(
                    program, cxpr_expr_ast_record_field_value(
                        program->bindings[i].ast, field_i), 0u);
                static_view = field && cxpr_expr_ast_kind_of(field) == CXPR_NODE_ARRAY;
            }
            if (static_view) continue;
            if (!cxpr_model_c_emit_record_leaves(
                    &b, program, program->bindings[i].ast, program->bindings[i].ast,
                    program->bindings[i].name, "", &ast_target, err)) {
                goto fail;
            }
            continue;
        }
        if (cxpr_model_ast_is_record_like(program, program->bindings[i].ast, 0u)) {
            cxpr_model_fused_record* layout = NULL;
            for (size_t record_i = 0u;
                 record_i < program->fused_record_count; ++record_i) {
                if (cxpr_model_names_match(
                        program->fused_records[record_i].name,
                        program->bindings[i].name)) {
                    layout = &program->fused_records[record_i];
                    break;
                }
            }
            if (layout && cxpr_expr_ast_kind_of(program->bindings[i].ast) ==
                              CXPR_NODE_FUNCTION_CALL) {
                for (size_t field_i = 0u;
                     field_i < layout->field_count; ++field_i) {
                    char qualified[768];
                    char* local_name;
                    char* expression;
                    const int written = snprintf(
                        qualified, sizeof(qualified), "%s.%s",
                        program->bindings[i].name,
                        layout->field_names[field_i]);
                    if (written <= 0 ||
                        (size_t)written >= sizeof(qualified)) goto fail;
                    local_name = cxpr_model_c_safe_name(qualified);
                    expression = cxpr_model_ast_field_expr_to_c(
                        program, program->bindings[i].ast,
                        layout->field_names[field_i], &ast_target, err, 0u);
                    if (!local_name || !expression) {
                        free(local_name);
                        free(expression);
                        goto fail;
                    }
                    cxpr_model_c_printf(
                        &b, "    const %s %s = (%s)(%s);\n",
                        layout->field_kinds[field_i] == CXPR_MODEL_RESULT_BOOL
                            ? "bool"
                            : layout->field_kinds[field_i] == CXPR_MODEL_RESULT_INT64
                                  ? "int64_t" : "double",
                        local_name,
                        layout->field_kinds[field_i] == CXPR_MODEL_RESULT_BOOL
                            ? "bool"
                            : layout->field_kinds[field_i] == CXPR_MODEL_RESULT_INT64
                                  ? "int64_t" : "double",
                        expression);
                    free(local_name);
                    free(expression);
                }
            }
            continue;
        }
        if (program->bindings[i].kind == CXPR_MODEL_BINDING_STATE_UPDATE) {
            size_t slot = cxpr_model_fused_slot_find(program->fused_slot_names,
                                                     program->fused_slot_count,
                                                     program->bindings[i].name);
            name = cxpr_model_c_prefixed_name("_cx_next_", program->bindings[i].name);
            if (slot == (size_t)-1) {
                free(name);
                name = NULL;
            } else if (name) {
                state_next_names[slot] = name;
            }
        } else {
            name = cxpr_model_c_safe_name(program->bindings[i].name);
            owns_name = true;
        }
        if (!name) goto oom;
        if (program->bindings[i].kind == CXPR_MODEL_BINDING_STATE_UPDATE &&
            cxpr_expr_ast_kind_of(program->bindings[i].ast) == CXPR_NODE_IDENTIFIER) {
            size_t slot = cxpr_model_fused_slot_find(
                program->fused_slot_names,
                program->fused_slot_count,
                program->bindings[i].name);
            expr = cxpr_expr_ast_to_c(program->bindings[i].ast, &ast_target, err);
            if (!expr || slot == (size_t)-1) {
                free(expr);
                goto fail;
            }
            free(state_next_names[slot]);
            state_next_names[slot] = expr;
            continue;
        }
        if (program->bindings[i].kind != CXPR_MODEL_BINDING_STATE_UPDATE) {
            const char* common = cxpr_model_c_find_common_binding_expr(
                program, i, needed_bindings, skip_bindings, cse_names);
            if (common) {
                cse_names[i] = cxpr_strdup(common);
                if (!cse_names[i]) {
                    if (owns_name) free(name);
                    goto oom;
                }
                cxpr_model_c_emit_source_comment(&b, ".cxpr", program->bindings[i].source);
                cxpr_model_c_printf(
                    &b, "    const %s %s = %s;\n",
                    program->bindings[i].result_kind == CXPR_MODEL_RESULT_BOOL
                        ? "bool"
                        : program->bindings[i].result_kind == CXPR_MODEL_RESULT_INT64
                        ? "int64_t"
                        : "double",
                    name, common);
                if (owns_name) free(name);
                continue;
            }
        }
        if (i + 1u < program->binding_count &&
            needed_bindings[i + 1u] &&
            !skip_bindings[i + 1u] &&
            program->bindings[i].kind != CXPR_MODEL_BINDING_STATE_UPDATE &&
            program->bindings[i + 1u].kind != CXPR_MODEL_BINDING_STATE_UPDATE) {
            char* next_name = cxpr_model_c_safe_name(program->bindings[i + 1u].name);
            if (!next_name) {
                if (owns_name) free(name);
                goto oom;
            }
            if (cxpr_model_c_emit_optimized_binding_pair(
                    &b,
                    name,
                    next_name,
                    program->bindings[i].ast,
                    program->bindings[i + 1u].ast,
                    &ast_target,
                    program,
                    err)) {
                skip_bindings[i + 1u] = true;
                cse_names[i] = cxpr_strdup(name);
                cse_names[i + 1u] = cxpr_strdup(next_name);
                if (!cse_names[i] || !cse_names[i + 1u]) {
                    free(next_name);
                    if (owns_name) free(name);
                    goto oom;
                }
                free(next_name);
                if (owns_name) free(name);
                continue;
            } else if (err && err->code != CXPR_OK) {
                free(next_name);
                if (owns_name) free(name);
                goto fail;
            }
            free(next_name);
        }
        {
            const cxpr_model_window_plan_node* window_node =
                cxpr_model_window_plan_find_ast(&window_plan, program->bindings[i].ast);
            if (window_node &&
                cxpr_model_c_emit_planned_roc_aggregate_binding(
                    &b, name, &window_plan, window_node, &ast_target, program, err)) {
                cse_names[i] = cxpr_strdup(name);
                if (!cse_names[i]) {
                    if (owns_name) free(name);
                    goto oom;
                }
                if (owns_name) free(name);
                continue;
            } else if (window_node &&
                       cxpr_model_c_emit_planned_simple_aggregate_binding(
                           &b, name, &window_plan, window_node, &ast_target, program, err)) {
                cse_names[i] = cxpr_strdup(name);
                if (!cse_names[i]) {
                    if (owns_name) free(name);
                    goto oom;
                }
                if (owns_name) free(name);
                continue;
            } else if (err && err->code != CXPR_OK) {
                if (owns_name) free(name);
                goto fail;
            }
        }
        if (cxpr_model_c_emit_optimized_single_binding(
                &b, name, program->bindings[i].ast, &ast_target, program, err)) {
            cse_names[i] = cxpr_strdup(name);
            if (!cse_names[i]) {
                if (owns_name) free(name);
                goto oom;
            }
            if (owns_name) free(name);
            continue;
        } else if (err && err->code != CXPR_OK) {
            if (owns_name) free(name);
            goto fail;
        }
        expr = cxpr_expr_ast_to_c(program->bindings[i].ast, &ast_target, err);
        if (!expr) {
            if (owns_name) free(name);
            goto fail;
        }
        cxpr_model_c_emit_source_comment(&b, ".cxpr", program->bindings[i].source);
        cxpr_model_c_printf(
            &b, "    const %s %s = %s;\n",
            program->bindings[i].result_kind == CXPR_MODEL_RESULT_BOOL
                ? "bool"
                : program->bindings[i].result_kind == CXPR_MODEL_RESULT_INT64
                ? "int64_t"
                : "double",
            name, expr);
        free(expr);
        cse_names[i] = cxpr_strdup(name);
        if (!cse_names[i]) {
            if (owns_name) free(name);
            goto oom;
        }
        if (owns_name) free(name);
    }
    for (size_t i = 0u; i < program->fused_commit_count; ++i) {
        char* next_name = state_next_names[program->fused_commits[i].state_slot];
        const cxpr_model_compiled_binding* state = NULL;
        const char* state_name = program->fused_slot_names[program->fused_commits[i].state_slot];
        char* field_name = cxpr_model_c_prefixed_name(
            "state_", state_name);
        if (!next_name) goto oom;
        if (!field_name) {
            free(field_name);
            goto oom;
        }
        for (size_t state_i = 0u; state_i < program->state_default_count; ++state_i) {
            if (cxpr_model_names_match(program->state_defaults[state_i].name, state_name)) {
                state = &program->state_defaults[state_i];
                break;
            }
        }
        if (state && state->declared_type == CXPR_MODEL_DECL_BUFFER) {
            cxpr_model_c_printf(&b,
                "    _cx_state->%s.values[_cx_state->%s.next] = %s;\n"
                "    _cx_state->%s.next = (_cx_state->%s.next + 1u) %% %zuu;\n"
                "    if (_cx_state->%s.count < %zuu) ++_cx_state->%s.count;\n",
                field_name, field_name, next_name, field_name, field_name,
                state->buffer_samples, field_name, state->buffer_samples, field_name);
        } else {
            cxpr_model_c_printf(&b, "    _cx_state->%s = %s;\n", field_name, next_name);
        }
        free(field_name);
    }
    for (size_t out_i = 0u; out_i < (output_indices ? selected_output_count : program->fused_output_count); ++out_i) {
        size_t i = output_indices ? output_indices[out_i] : out_i;
        const char* name;
        size_t state_slot = 0u;
        if (i >= program->fused_output_count) goto fail;
        name = program->fused_outputs[i].name;
        if (cxpr_model_c_symbol_is_state(program, name, &state_slot)) {
            char* field_name = cxpr_model_c_prefixed_name("state_", name);
            (void)state_slot;
            if (!field_name) {
                free(field_name);
                goto oom;
            }
            cxpr_model_c_emit_source_comment(&b, ".cxpr", cxpr_model_c_source_for_name(program, name));
            cxpr_model_c_printf(&b, "    _cx_outputs[%zu] = %s(_cx_state->%s);\n",
                                out_i,
                                program->fused_outputs[i].result_kind == CXPR_MODEL_RESULT_BOOL ? "cxpr_bool" :
                                program->fused_outputs[i].result_kind == CXPR_MODEL_RESULT_INT64 ? "cxpr_int64" : "cxpr_num",
                                field_name);
            free(field_name);
        } else {
            char* local_name = NULL;
            const cxpr_model_compiled_binding* output_binding =
                cxpr_model_c_binding_for_name(program, name);
            size_t output_binding_index = output_binding
                ? (size_t)(output_binding - program->bindings) : (size_t)-1;
            if (output_binding &&
                cxpr_model_c_output_alias_can_inline(
                    program, output_binding_index)) {
                local_name = cxpr_expr_ast_to_c(
                    output_binding->ast, &ast_target, err);
            } else {
                local_name = cxpr_model_c_safe_name(name);
            }
            if (!local_name) {
                static CXPR_THREAD_LOCAL char output_error[512];
                snprintf(output_error, sizeof(output_error),
                         "Failed to emit model C output '%s': %s",
                         name ? name : "?", err && err->message ? err->message : "unknown error");
                if (err) {
                    err->code = CXPR_ERR_SYNTAX;
                    err->message = output_error;
                }
                goto fail;
            }
            cxpr_model_c_emit_source_comment(&b, ".cxpr", cxpr_model_c_source_for_name(program, name));
            cxpr_model_c_printf(&b, "    _cx_outputs[%zu] = %s(%s);\n", out_i,
                                program->fused_outputs[i].result_kind == CXPR_MODEL_RESULT_BOOL ? "cxpr_bool" :
                                program->fused_outputs[i].result_kind == CXPR_MODEL_RESULT_INT64 ? "cxpr_int64" : "cxpr_num",
                                local_name);
            free(local_name);
        }
    }
    for (size_t i = 0u; i < program->history_spec_count; ++i) {
        size_t depth = program->history_specs[i].depth;
        size_t capacity = cxpr_model_c_history_capacity(depth);
        char* current = NULL;
        if (program->history_specs[i].target) {
            current = cxpr_model_ast_expr_to_c(program,
                                               program->history_specs[i].target,
                                               function_name,
                                               literal_param_values,
                                               literal_param_count,
                                               ast_target_data.child_call_keys,
                                               ast_target_data.child_call_child_indices,
                                               ast_target_data.child_call_count,
                                               err);
        } else {
            current = cxpr_model_c_current_symbol_expr(
                program, state_next_names, program->history_specs[i].name, err);
        }
        if (!current) goto fail;
        if (depth > 0u) {
            if (cxpr_model_c_history_use_shift(depth)) {
                for (size_t j = depth; j > 1u; --j) {
                    cxpr_model_c_printf(&b, "    _cx_state->history_%zu.values[%zu] = _cx_state->history_%zu.values[%zu];\n",
                                        i,
                                        j - 1u,
                                        i,
                                        j - 2u);
                }
                cxpr_model_c_printf(
                    &b,
                    "    _cx_state->history_%zu.values[0] = %s;\n",
                    i,
                    current);
            } else if (cxpr_model_c_is_power_of_two(capacity)) {
                cxpr_model_c_printf(
                    &b,
                    "    { const double _cx_history_value_%zu = %s; _cx_state->history_%zu.values[_cx_history_next_%zu] = _cx_history_value_%zu; _cx_state->history_%zu.next = (%s)((_cx_history_next_%zu + 1u) & %zuu); }\n",
                    i,
                    current,
                    i,
                    i,
                    i,
                    i,
                    cxpr_model_c_history_counter_type(capacity),
                    i,
                    capacity - 1u);
            } else {
                cxpr_model_c_printf(
                    &b,
                    "    { const double _cx_history_value_%zu = %s; _cx_state->history_%zu.values[_cx_history_next_%zu] = _cx_history_value_%zu; _cx_state->history_%zu.next = (%s)((_cx_history_next_%zu + 1u) %% %zuu); }\n",
                    i,
                    current,
                    i,
                    i,
                    i,
                    i,
                    cxpr_model_c_history_counter_type(capacity),
                    i,
                    capacity);
            }
        }
        free(current);
    }
    cxpr_model_c_puts(&b, "}\n");
    if (ast_target_data.resample_history) {
        cxpr_model_c_printf(&b, "static const size_t %s_resample_history[] = {", safe_name);
        for (size_t i = 0u; i < program->resample_requirement_count; ++i)
            cxpr_model_c_printf(&b, "%zuu,", ast_target_data.resample_history[i]);
        cxpr_model_c_puts(&b, "};\n");
    }
    if (b.oom) goto oom;
    for (size_t i = 0u; i < program->fused_slot_count; ++i) free(state_next_names[i]);
    free(state_next_names);
    free(needed_bindings);
    free(skip_bindings);
    for (size_t i = 0u; i < program->binding_count; ++i) free(cse_names[i]);
    free(cse_names);
    for (size_t i = 0u; i < ast_target_data.child_call_count; ++i) {
        free(ast_target_data.child_call_keys[i]);
    }
    free(ast_target_data.child_call_keys);
    free(ast_target_data.child_call_child_indices);
    for (size_t i = 0u; i < local_cse.count; ++i) {
        free(local_cse.exprs[i]);
        free(local_cse.names[i]);
    }
    free(local_cse.exprs);
    free(local_cse.names);
    free(ast_target_data.resample_cse);
    free(ast_target_data.resample_history);
    free(safe_name);
    cxpr_model_window_plan_free(&window_plan);
    *out_source = b.data;
    return true;

oom:
    cxpr_model_set_error(err, CXPR_ERR_OUT_OF_MEMORY, "Out of memory", 0, 0);
fail:
    free(safe_name);
    if (state_next_names) {
        for (size_t i = 0u; i < program->fused_slot_count; ++i) free(state_next_names[i]);
        free(state_next_names);
    }
    free(needed_bindings);
    free(skip_bindings);
    if (cse_names) {
        for (size_t i = 0u; i < program->binding_count; ++i) free(cse_names[i]);
        free(cse_names);
    }
    for (size_t i = 0u; i < ast_target_data.child_call_count; ++i) {
        free(ast_target_data.child_call_keys[i]);
    }
    free(ast_target_data.child_call_keys);
    free(ast_target_data.child_call_child_indices);
    for (size_t i = 0u; i < local_cse.count; ++i) {
        free(local_cse.exprs[i]);
        free(local_cse.names[i]);
    }
    free(local_cse.exprs);
    free(local_cse.names);
    free(ast_target_data.resample_cse);
    free(ast_target_data.resample_history);
    cxpr_model_window_plan_free(&window_plan);
    free(b.data);
    return false;
}
