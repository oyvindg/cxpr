#include "core.h"
#include "model/internal.h"
#include "model/window/plan.h"
#include "registry/internal.h"
#include <cxpr/codegen.h>
#include <stdlib.h>

static void cxpr_model_compiled_binding_free(cxpr_model_compiled_binding* binding) {
    if (!binding) return;
    free(binding->name);
    free(binding->source);
    cxpr_expr_ast_free(binding->ast);
    binding->name = NULL;
    binding->source = NULL;
    binding->name_hash = 0u;
    binding->result_kind = CXPR_MODEL_RESULT_UNKNOWN;
    binding->ast = NULL;
}

static bool cxpr_model_eval_ast_bool_result(const cxpr_expr_ast* ast,
                                            const cxpr_context* ctx,
                                            const cxpr_registry* reg,
                                            bool* out_value,
                                            cxpr_error* err) {
    cxpr_value value = {0};
    if (!cxpr_eval_ast(ast, ctx, reg, &value, err)) return false;
    if (value.type != CXPR_VALUE_BOOL) {
        cxpr_value_free(&value);
        if (err) {
            err->code = CXPR_ERR_TYPE_MISMATCH;
            err->message = "Expression did not evaluate to bool";
        }
        return false;
    }
    if (out_value) *out_value = value.b;
    cxpr_value_free(&value);
    return true;
}

void cxpr_model_context_set_compiled_number(cxpr_context* ctx,
                                            const cxpr_model_compiled_binding* binding,
                                            double value) {
    if (!ctx || !binding || !binding->name) return;
    cxpr_context_set_prehashed(ctx, binding->name, binding->name_hash, value);
}

void cxpr_model_context_set_compiled_bool(cxpr_context* ctx,
                                          const cxpr_model_compiled_binding* binding,
                                          bool value) {
    if (!ctx || !binding || !binding->name) return;
    cxpr_context_set_bool(ctx, binding->name, value);
}

void cxpr_model_context_set_compiled_typed(cxpr_context* ctx,
                                           const cxpr_model_compiled_binding* binding,
                                           const cxpr_value* value) {
    if (!ctx || !binding || !binding->name || !value) return;
    cxpr_context_set_value(ctx, binding->name, value);
}

static void cxpr_model_history_spec_free(cxpr_model_history_spec* spec) {
    if (!spec) return;
    free(spec->name);
    cxpr_expr_ast_free(spec->target);
    spec->name = NULL;
    spec->target = NULL;
    spec->depth = 0u;
}

void cxpr_model_compiled_free(cxpr_model_compiled* program) {
    if (!program) return;
    cxpr_model_fused_program_clear(program);
    for (size_t i = 0; i < program->constant_count; ++i) {
        cxpr_model_compiled_binding_free(&program->constants[i]);
    }
    free(program->constants);
    for (size_t i = 0u; i < program->assert_count; ++i) {
        free(program->asserts[i].source);
        free(program->asserts[i].description);
        cxpr_expr_ast_free(program->asserts[i].expr);
    }
    free(program->asserts);
    for (size_t i = 0u; i < program->optimize_dimension_count; ++i) {
        free((char*)program->optimize_dimensions[i].name);
        free((double*)program->optimize_dimensions[i].values);
    }
    free(program->optimize_dimensions);
    for (size_t i = 0u; i < program->optimize_objective_count; ++i)
        free((char*)program->optimize_objectives[i].name);
    free(program->optimize_objectives);
    for (size_t i = 0; i < program->state_default_count; ++i) {
        cxpr_model_compiled_binding_free(&program->state_defaults[i]);
    }
    free(program->state_defaults);
    for (size_t i = 0; i < program->binding_count; ++i) {
        cxpr_model_compiled_binding_free(&program->bindings[i]);
    }
    free(program->bindings);
    for (size_t i = 0; i < program->input_count; ++i) free(program->inputs[i]);
    free(program->inputs);
    free(program->input_is_explicit);
    free(program->input_declared_types);
    free(program->input_element_types);
    free(program->input_view_ranks);
    free(program->input_view_shapes);
    free(program->pipe_target);
    free(program->invalid_input_guard);
    for (size_t i = 0; i < program->child_count; ++i) {
        free(program->children[i].name);
        free(program->children[i].pipe_target);
        for (size_t field = 0u;
             field < program->children[i].source_field_count;
             ++field) {
            free(program->children[i].source_field_paths[field]);
        }
        free(program->children[i].source_field_paths);
        free(program->children[i].source_field_input_indices);
        for (size_t j = 0u; j < program->children[i].rooted_arg_field_count; ++j) {
            free(program->children[i].rooted_arg_names[j]);
            free(program->children[i].rooted_arg_field_paths[j]);
        }
        free(program->children[i].rooted_arg_names);
        free(program->children[i].rooted_arg_field_paths);
        free(program->children[i].rooted_arg_input_indices);
    }
    free(program->children);
    for (size_t i = 0; i < program->history_spec_count; ++i) {
        cxpr_model_history_spec_free(&program->history_specs[i]);
    }
    free(program->history_specs);
    for (size_t i = 0; i < program->resample_requirement_count; ++i) {
        free(program->resample_requirements[i].source_name);
        free(program->resample_requirements[i].canonical);
    }
    free(program->resample_requirements);
    for (size_t i = 0; i < program->output_count; ++i) free(program->outputs[i]);
    free(program->outputs);
    free(program->output_declared_types);
    free(program->output_element_types);
    if (program->owns_registry) cxpr_registry_free(program->registry);
    free(program);
}

bool cxpr_model_compiled_check_asserts(const cxpr_model_compiled* program,
                                       const cxpr_context* ctx,
                                       const cxpr_registry* reg,
                                       cxpr_error* err) {
    if (!program || !ctx) return false;
    for (size_t i = 0u; i < program->assert_count; ++i) {
        bool passed = false;
        if (!cxpr_model_eval_ast_bool_result(
                program->asserts[i].expr, ctx, reg, &passed, err)) return false;
        if (!passed) {
            if (err) {
                static CXPR_THREAD_LOCAL char message[512];
                err->code = CXPR_ERR_ASSERTION_FAILED;
                snprintf(message, sizeof(message), "%s",
                         program->asserts[i].description &&
                         program->asserts[i].description[0]
                             ? program->asserts[i].description : "Assertion failed");
                err->message = message;
                if (program->asserts[i].has_span) {
                    err->line = program->asserts[i].span.start.line;
                    err->column = program->asserts[i].span.start.column;
                }
            }
            return false;
        }
    }
    return true;
}

size_t cxpr_model_compiled_resample_requirement_count(
    const cxpr_model_compiled* program) {
    return program ? program->resample_requirement_count : 0u;
}

const char* cxpr_model_compiled_resample_requirement_source(
    const cxpr_model_compiled* program, size_t index) {
    return program && index < program->resample_requirement_count
        ? program->resample_requirements[index].source_name : NULL;
}

int64_t cxpr_model_compiled_resample_requirement_duration_ns(
    const cxpr_model_compiled* program, size_t index) {
    return program && index < program->resample_requirement_count
        ? program->resample_requirements[index].duration_ns : 0;
}

const char* cxpr_model_compiled_resample_requirement_interval(
    const cxpr_model_compiled* program, size_t index) {
    return program && index < program->resample_requirement_count
        ? program->resample_requirements[index].canonical : NULL;
}

cxpr_model_result_kind cxpr_model_compiled_resample_requirement_result_kind(
    const cxpr_model_compiled* program, size_t index) {
    return program && index < program->resample_requirement_count
        ? program->resample_requirements[index].result_kind
        : CXPR_MODEL_RESULT_UNKNOWN;
}

bool cxpr_model_compiled_seed_defaults(const cxpr_model_compiled* program,
                                      cxpr_context* ctx,
                                      const cxpr_registry* reg,
                                      cxpr_error* err) {
    const cxpr_registry* eval_reg;
    if (err) *err = (cxpr_error){0};
    if (!program || !ctx) {
        cxpr_model_set_error(err, CXPR_ERR_SYNTAX, "Invalid model default arguments", 0, 0);
        return false;
    }
    eval_reg = program->registry ? program->registry : reg;

    for (size_t i = 0; i < program->constant_count; ++i) {
        cxpr_value value = {0};
        if (!cxpr_eval_ast(program->constants[i].ast, ctx, eval_reg, &value, err)) {
            return false;
        }
        cxpr_context_set_param_value(ctx, program->constants[i].name, &value);
        cxpr_value_free(&value);
    }

    if (err) err->code = CXPR_OK;
    return true;
}

bool cxpr_model_compiled_eval(const cxpr_model_compiled* program,
                             cxpr_context* ctx,
                             const cxpr_registry* reg,
                             cxpr_error* err) {
    const cxpr_registry* eval_reg;
    if (err) *err = (cxpr_error){0};
    if (!program || !ctx) {
        cxpr_model_set_error(err, CXPR_ERR_SYNTAX, "Invalid model eval arguments", 0, 0);
        return false;
    }
    eval_reg = program->registry ? program->registry : reg;

    for (size_t i = 0; i < program->binding_count; ++i) {
        if (program->bindings[i].result_kind == CXPR_MODEL_RESULT_NUMBER) {
            double value = 0.0;
            if (!cxpr_eval_ast_number(
                    program->bindings[i].ast, ctx, eval_reg, &value, err)) {
                return false;
            }
            cxpr_model_context_set_compiled_number(ctx, &program->bindings[i], value);
        } else if (program->bindings[i].result_kind == CXPR_MODEL_RESULT_BOOL) {
            bool value = false;
            if (!cxpr_model_eval_ast_bool_result(
                    program->bindings[i].ast, ctx, eval_reg, &value, err)) {
                return false;
            }
            cxpr_model_context_set_compiled_bool(ctx, &program->bindings[i], value);
        } else {
            cxpr_value value = {0};
            if (!cxpr_eval_ast(program->bindings[i].ast, ctx, eval_reg, &value, err)) {
                return false;
            }
            cxpr_model_context_set_compiled_typed(ctx, &program->bindings[i], &value);
            cxpr_value_free(&value);
        }
    }

    if (err) err->code = CXPR_OK;
    return true;
}

size_t cxpr_model_compiled_binding_count(const cxpr_model_compiled* program) {
    return program ? program->binding_count : 0;
}

const char* cxpr_model_compiled_binding_name(const cxpr_model_compiled* program, size_t index) {
    return program && index < program->binding_count ? program->bindings[index].name : NULL;
}

cxpr_model_binding_kind cxpr_model_compiled_binding_kind(const cxpr_model_compiled* program,
                                                        size_t index) {
    return program && index < program->binding_count
               ? program->bindings[index].kind
               : CXPR_MODEL_BINDING_EXPR;
}

cxpr_model_result_kind cxpr_model_compiled_binding_result_kind(
    const cxpr_model_compiled* program,
    size_t index) {
    return program && index < program->binding_count
               ? program->bindings[index].result_kind
               : CXPR_MODEL_RESULT_UNKNOWN;
}

size_t cxpr_model_compiled_param_count(const cxpr_model_compiled* program) {
    return program ? program->constant_count : 0u;
}

const char* cxpr_model_compiled_param_name(const cxpr_model_compiled* program, size_t index) {
    return program && index < program->constant_count ? program->constants[index].name : NULL;
}

cxpr_model_result_kind cxpr_model_compiled_param_result_kind(
    const cxpr_model_compiled* program,
    size_t index) {
    return program && index < program->constant_count
               ? program->constants[index].result_kind
               : CXPR_MODEL_RESULT_UNKNOWN;
}

size_t cxpr_model_compiled_state_default_count(const cxpr_model_compiled* program) {
    return program ? program->state_default_count : 0u;
}

const char* cxpr_model_compiled_state_default_name(const cxpr_model_compiled* program,
                                                  size_t index) {
    return program && index < program->state_default_count
               ? program->state_defaults[index].name
               : NULL;
}

cxpr_model_result_kind cxpr_model_compiled_state_default_result_kind(
    const cxpr_model_compiled* program,
    size_t index) {
    return program && index < program->state_default_count
               ? program->state_defaults[index].result_kind
               : CXPR_MODEL_RESULT_UNKNOWN;
}

size_t cxpr_model_compiled_output_count(const cxpr_model_compiled* program) {
    return program ? program->output_count : 0;
}

const char* cxpr_model_compiled_output_name(const cxpr_model_compiled* program, size_t index) {
    return program && index < program->output_count ? program->outputs[index] : NULL;
}

size_t cxpr_model_compiled_input_count(const cxpr_model_compiled* program) {
    return program ? program->input_count : 0u;
}

const char* cxpr_model_compiled_input_name(const cxpr_model_compiled* program, size_t index) {
    return program && index < program->input_count ? program->inputs[index] : NULL;
}

bool cxpr_model_compiled_input_view_requirement(
    const cxpr_model_compiled* program, size_t index,
    cxpr_model_element_type* element_type, size_t* rank,
    size_t max_shape[CXPR_VIEW_MAX_RANK]) {
    if (!program || index >= program->input_count || !program->input_declared_types ||
        program->input_declared_types[index] != CXPR_MODEL_DECL_VIEW ||
        !program->input_view_ranks || !program->input_view_shapes) return false;
    if (element_type) *element_type = program->input_element_types[index];
    if (rank) *rank = program->input_view_ranks[index];
    if (max_shape) for (size_t i = 0u; i < CXPR_VIEW_MAX_RANK; ++i)
        max_shape[i] = program->input_view_shapes[index * CXPR_VIEW_MAX_RANK + i];
    return true;
}

bool cxpr_model_compiled_input_is_explicit(const cxpr_model_compiled* program, size_t index) {
    return program && index < program->input_count && program->input_is_explicit
        ? program->input_is_explicit[index] : false;
}

uint64_t cxpr_model_compiled_input_schema_fingerprint(const cxpr_model_compiled* program) {
    return program ? program->input_schema_fingerprint : 0u;
}

size_t cxpr_model_compiled_child_count(const cxpr_model_compiled* program) {
    return program ? program->child_count : 0u;
}

const cxpr_model_compiled* cxpr_model_compiled_child_program(
    const cxpr_model_compiled* program, size_t index) {
    return program && index < program->child_count ? program->children[index].program : NULL;
}

const char* cxpr_model_compiled_child_name(const cxpr_model_compiled* program, size_t index) {
    return program && index < program->child_count ? program->children[index].name : NULL;
}

const char* cxpr_model_compiled_child_pipe_target(const cxpr_model_compiled* program, size_t index) {
    return program && index < program->child_count ? program->children[index].pipe_target : NULL;
}

size_t cxpr_model_compiled_history_count(const cxpr_model_compiled* program) {
    return program ? program->history_spec_count : 0u;
}

const char* cxpr_model_compiled_history_name(const cxpr_model_compiled* program, size_t index) {
    return program && index < program->history_spec_count
               ? program->history_specs[index].name
               : NULL;
}

size_t cxpr_model_compiled_history_depth(const cxpr_model_compiled* program, size_t index) {
    return program && index < program->history_spec_count
               ? program->history_specs[index].depth
               : 0u;
}

size_t cxpr_model_compiled_function_count(const cxpr_model_compiled* program) {
    return program && program->registry ? program->registry->count : 0u;
}

cxpr_model_backend_kind cxpr_model_compiled_requested_backend(const cxpr_model_compiled* program) {
    return program ? program->requested_backend : CXPR_MODEL_BACKEND_AUTO;
}

cxpr_model_backend_kind cxpr_model_compiled_backend(const cxpr_model_compiled* program) {
    return program ? program->selected_backend : CXPR_MODEL_BACKEND_AUTO;
}

bool cxpr_model_compiled_fusion_enabled(const cxpr_model_compiled* program) {
    return program && program->compile_fuse;
}

bool cxpr_model_compiled_trace_enabled(const cxpr_model_compiled* program) {
    return program && program->compile_trace;
}

bool cxpr_model_compiled_uses_fast_path(const cxpr_model_compiled* program) {
    return program && program->has_fused_ir;
}

size_t cxpr_model_compiled_fast_path_instruction_count(const cxpr_model_compiled* program) {
    return program && program->has_fused_ir ? program->fused_ir.count : 0u;
}

const char* cxpr_model_compiled_fast_path_reason(const cxpr_model_compiled* program) {
    return program ? program->fused_disabled_opcode : NULL;
}

size_t cxpr_model_compiled_fast_path_slot_count(const cxpr_model_compiled* program) {
    return program ? program->fused_slot_count : 0u;
}

const char* cxpr_model_compiled_fast_path_slot_name(const cxpr_model_compiled* program, size_t index) {
    return program && index < program->fused_slot_count ? program->fused_slot_names[index] : NULL;
}

size_t cxpr_model_compiled_fast_path_input_count(const cxpr_model_compiled* program) {
    return program ? program->fused_input_count : 0u;
}

const char* cxpr_model_compiled_fast_path_input_name(const cxpr_model_compiled* program, size_t index) {
    return program && index < program->fused_input_count ? program->fused_inputs[index].name : NULL;
}

size_t cxpr_model_compiled_fast_path_input_slot(const cxpr_model_compiled* program, size_t index) {
    return program && index < program->fused_input_count ? program->fused_inputs[index].slot : (size_t)-1;
}

cxpr_model_result_kind cxpr_model_compiled_fast_path_input_result_kind(
    const cxpr_model_compiled* program,
    size_t index) {
    return program && index < program->fused_input_count
               ? program->fused_inputs[index].result_kind
               : CXPR_MODEL_RESULT_UNKNOWN;
}

size_t cxpr_model_compiled_fast_path_export_count(const cxpr_model_compiled* program) {
    return program ? program->fused_export_count : 0u;
}

const char* cxpr_model_compiled_fast_path_export_name(const cxpr_model_compiled* program, size_t index) {
    return program && index < program->fused_export_count ? program->fused_exports[index].name : NULL;
}

size_t cxpr_model_compiled_fast_path_export_slot(const cxpr_model_compiled* program, size_t index) {
    return program && index < program->fused_export_count ? program->fused_exports[index].slot : (size_t)-1;
}

cxpr_model_result_kind cxpr_model_compiled_fast_path_export_result_kind(
    const cxpr_model_compiled* program,
    size_t index) {
    return program && index < program->fused_export_count
               ? program->fused_exports[index].result_kind
               : CXPR_MODEL_RESULT_UNKNOWN;
}

size_t cxpr_model_compiled_fast_path_output_count(const cxpr_model_compiled* program) {
    return program ? program->fused_output_count : 0u;
}

const char* cxpr_model_compiled_fast_path_output_name(const cxpr_model_compiled* program, size_t index) {
    return program && index < program->fused_output_count ? program->fused_outputs[index].name : NULL;
}

size_t cxpr_model_compiled_fast_path_output_slot(const cxpr_model_compiled* program, size_t index) {
    return program && index < program->fused_output_count ? program->fused_outputs[index].slot : (size_t)-1;
}

cxpr_model_result_kind cxpr_model_compiled_fast_path_output_result_kind(
    const cxpr_model_compiled* program,
    size_t index) {
    return program && index < program->fused_output_count
               ? program->fused_outputs[index].result_kind
               : CXPR_MODEL_RESULT_UNKNOWN;
}

static cxpr_model_result_kind cxpr_model_slot_result_kind_by_name(
    const cxpr_model_slot_ref* slots,
    size_t count,
    const char* name) {
    size_t i;
    if (!slots || !name) return CXPR_MODEL_RESULT_UNKNOWN;
    for (i = 0u; i < count; ++i) {
        if (slots[i].name && strcmp(slots[i].name, name) == 0) {
            return slots[i].result_kind;
        }
    }
    return CXPR_MODEL_RESULT_UNKNOWN;
}

cxpr_model_result_kind cxpr_model_compiled_output_result_kind(
    const cxpr_model_compiled* program,
    size_t index) {
    const char* name = cxpr_model_compiled_output_name(program, index);
    if (program && index < program->output_count &&
        program->output_declared_types &&
        program->output_declared_types[index] == CXPR_MODEL_DECL_INT)
        return CXPR_MODEL_RESULT_INT64;
    if (program && name) {
        for (size_t i = 0u; i < program->binding_count; ++i) {
            if (program->bindings[i].name &&
                cxpr_model_names_match(program->bindings[i].name, name))
                return program->bindings[i].result_kind;
        }
        for (size_t i = 0u; i < program->state_default_count; ++i) {
            if (program->state_defaults[i].name &&
                cxpr_model_names_match(program->state_defaults[i].name, name))
                return program->state_defaults[i].result_kind;
        }
    }
    return program
               ? cxpr_model_slot_result_kind_by_name(
                     program->fused_outputs, program->fused_output_count, name)
               : CXPR_MODEL_RESULT_UNKNOWN;
}

cxpr_model_result_kind cxpr_model_compiled_input_result_kind(
    const cxpr_model_compiled* program,
    size_t index) {
    const char* name = cxpr_model_compiled_input_name(program, index);
    if (program && index < program->input_count &&
        program->input_declared_types) {
        if (program->input_declared_types[index] == CXPR_MODEL_DECL_INT)
            return CXPR_MODEL_RESULT_INT64;
        if (program->input_declared_types[index] == CXPR_MODEL_DECL_BOOL)
            return CXPR_MODEL_RESULT_BOOL;
        if (program->input_declared_types[index] == CXPR_MODEL_DECL_NUMBER)
            return CXPR_MODEL_RESULT_NUMBER;
    }
    if (program) {
        const cxpr_model_result_kind kind = cxpr_model_slot_result_kind_by_name(
            program->fused_inputs, program->fused_input_count, name);
        return kind != CXPR_MODEL_RESULT_UNKNOWN
            ? kind : CXPR_MODEL_RESULT_NUMBER;
    }
    return CXPR_MODEL_RESULT_UNKNOWN;
}

size_t cxpr_model_compiled_fast_path_commit_count(const cxpr_model_compiled* program) {
    return program ? program->fused_commit_count : 0u;
}

size_t cxpr_model_compiled_fast_path_commit_state_slot(const cxpr_model_compiled* program, size_t index) {
    return program && index < program->fused_commit_count ? program->fused_commits[index].state_slot : (size_t)-1;
}

size_t cxpr_model_compiled_fast_path_commit_update_slot(const cxpr_model_compiled* program, size_t index) {
    return program && index < program->fused_commit_count ? program->fused_commits[index].update_slot : (size_t)-1;
}

static bool cxpr_model_history_use_shift(size_t depth) {
    return depth <= 4u;
}

static size_t CXPR_MODEL_MAYBE_UNUSED
cxpr_model_history_capacity(size_t depth) {
    size_t capacity = 1u;
    if (cxpr_model_history_use_shift(depth)) return depth;
    while (capacity < depth && capacity <= ((size_t)-1) / 2u) capacity *= 2u;
    return capacity < depth ? depth : capacity;
}

static size_t CXPR_MODEL_MAYBE_UNUSED
cxpr_model_compiled_c_extra_slot_count(const cxpr_model_compiled* program) {
    (void)program;
    return 0u;
}

size_t cxpr_model_compiled_c_slot_count(const cxpr_model_compiled* program) {
    (void)program;
    return 0u;
}

size_t cxpr_model_compiled_c_param_count(const cxpr_model_compiled* program) {
    return program ? program->constant_count : 0u;
}

const char* cxpr_model_compiled_c_param_name(const cxpr_model_compiled* program, size_t index) {
    return program && index < program->constant_count ? program->constants[index].name : NULL;
}

size_t cxpr_model_compiled_call_param_count(const cxpr_model_compiled* program) {
    size_t explicit_count = 0u;
    if (!program) return 0u;
    for (size_t i = 0u; i < program->constant_count; ++i) {
        if (program->constants[i].is_call_param) ++explicit_count;
    }
    return explicit_count > 0u ? explicit_count : program->constant_count;
}

const char* cxpr_model_compiled_call_param_name(const cxpr_model_compiled* program,
                                               size_t index) {
    size_t explicit_count = 0u;
    size_t cursor = 0u;
    if (!program) return NULL;
    for (size_t i = 0u; i < program->constant_count; ++i) {
        if (program->constants[i].is_call_param) ++explicit_count;
    }
    for (size_t i = 0u; i < program->constant_count; ++i) {
        if (explicit_count > 0u && !program->constants[i].is_call_param) continue;
        if (cursor++ == index) return program->constants[i].name;
    }
    return NULL;
}
