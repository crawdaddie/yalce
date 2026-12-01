#include "./infer_application.h"
#include "serde.h"
#include "type_ser.h"
#include "types/builtins.h"
#include <string.h>

static ModuleTypeMeta *get_module_type_meta(Type *type) {
  if (!type) {
    return NULL;
  }
  Type *cur = type;
  while (cur && cur->kind == T_FN) {
    cur = cur->data.T_FN.to;
  }
  if (cur && cur->kind == T_MODULE) {
    return (ModuleTypeMeta *)cur->meta;
  }
  return NULL;
}

static Type *infer_module_type_arg(Ast *arg_ast, TICtx *ctx) {
  if (!arg_ast || arg_ast->tag != AST_IDENTIFIER) {
    return type_error(arg_ast, "Expected a type identifier as module type argument");
  }

  const char *name = arg_ast->data.AST_IDENTIFIER.value;
  Type *builtin = lookup_builtin_type(name);
  if (builtin) {
    return builtin;
  }

  TypeEnv *ref = lookup_type_ref(ctx->env, name);
  if (ref && ref->md.type == BT_TYPE_DECL) {
    return ref->type;
  }

  return type_error(arg_ast, "Unknown type argument '%s'", name);
}

static bool is_identifier_named(Ast *ast, const char *name) {
  return ast && ast->tag == AST_IDENTIFIER &&
         strcmp(ast->data.AST_IDENTIFIER.value, name) == 0;
}

static bool is_void_arg_function_type(Type *type) {
  return type && type->kind == T_FN && type->data.T_FN.from &&
         type->data.T_FN.from->kind == T_VOID;
}

static Type *cor_zip_struct_field_type(Type *field_type) {
  if (!field_type) {
    return NULL;
  }
  if (is_coroutine_type(field_type)) {
    return field_type->data.T_CONS.args[0];
  }
  if (is_void_arg_function_type(field_type)) {
    return fn_return_type(field_type);
  }
  return field_type;
}

static Type *infer_cor_zip_struct_application(Ast *ast, TICtx *ctx) {
  if (ast->data.AST_APPLICATION.len != 1) {
    return type_error(ast, "cor_zip_struct expects one tuple/record argument");
  }

  Ast *struct_ast = ast->data.AST_APPLICATION.args;
  Type *struct_type = infer_expr(struct_ast, ctx);
  if (!struct_type) {
    return NULL;
  }
  if (struct_type->kind != T_CONS) {
    return type_error(struct_ast,
                      "cor_zip_struct expects a tuple/record argument");
  }

  int len = struct_type->data.T_CONS.num_args;
  Type **yield_fields = t_alloc(sizeof(Type *) * len);
  for (int i = 0; i < len; i++) {
    yield_fields[i] =
        cor_zip_struct_field_type(struct_type->data.T_CONS.args[i]);
    if (!yield_fields[i]) {
      return NULL;
    }
  }

  Type *yield_tuple = create_tuple_type(len, yield_fields);
  yield_tuple->data.T_CONS.names = struct_type->data.T_CONS.names;
  return create_coroutine_instance_type(yield_tuple);
}

Type *callable_view(Type *type) {
  if (type && is_coroutine_type(type)) {
    return type_fn(&t_void, create_option_type(type->data.T_CONS.args[0]));
  }
  return type;
}

// Expand a Variadic template to match a target function type's arity.
// variadic = Variadic(Double -> Double), target = a -> b -> R (arity 2)
// → produces Double -> Double -> Double (repeating the last param).
static Type *extend_variadic_template(Type *variadic, Type *target) {
  Type *variadic_fn = variadic->data.T_CONS.args[0];
  int target_arity = fn_type_args_len(target);
  int template_arity = fn_type_args_len(variadic_fn);

  if (!variadic_fn || variadic_fn->kind != T_FN || target->kind != T_FN ||
      template_arity <= 0 || target_arity < template_arity) {
    return NULL;
  }

  Type **param_types = t_alloc(sizeof(Type *) * target_arity);
  Type *last_param_type = NULL;
  int fixed_prefix_arity = template_arity - 1;
  int i = 0;

  for (Type *v = variadic_fn; v && v->kind == T_FN; v = v->data.T_FN.to, i++) {
    last_param_type = v->data.T_FN.from;
    if (i < fixed_prefix_arity) {
      param_types[i] = deep_copy_type(v->data.T_FN.from);
    }
  }

  for (i = fixed_prefix_arity; i < target_arity; i++) {
    param_types[i] = deep_copy_type(last_param_type);
  }

  return create_type_multi_param_fn(
      target_arity, param_types, deep_copy_type(fn_return_type(variadic_fn)));
}

// Like extend_variadic_template, but for a target whose first parameter is a
// unit (void) argument — `fn () -> R`. Such a lambda has no real signal
// argument, so matching `Variadic(Double ... -> Double)` should yield `() ->
// R` (the void param preserved) rather than forcing the void arg to the
// template's repeated Double.
static Type *extend_variadic_template_void(Type *variadic, Type *target) {
  Type *variadic_fn = variadic->data.T_CONS.args[0];
  if (!variadic_fn || variadic_fn->kind != T_FN || target->kind != T_FN) {
    return NULL;
  }
  // `() -> R`: one void param, result is the target's return type.
  return type_fn(&t_void, deep_copy_type(fn_return_type(variadic_fn)));
}

// Check if a type carries a Variadic constraint (stored on meta).
// Returns the Variadic T_CONS if present, NULL otherwise.
static Type *get_variadic_constraint(Type *t) {
  if (t && t->meta) {
    Type *constraint = (Type *)t->meta;
    if (constraint->kind == T_CONS &&
        strcmp(constraint->data.T_CONS.name, "Variadic") == 0) {
      return constraint;
    }
  }
  return NULL;
}

static bool types_compatible_ignoring_closure_meta(Type *param_type,
                                                   Type *arg_type) {
  if (!param_type || !arg_type) {
    return false;
  }

  if (is_array_type(param_type) && is_array_type(arg_type)) {
    Type *param_elem = param_type->data.T_CONS.args[0];
    Type *arg_elem = arg_type->data.T_CONS.args[0];
    // Captured environments vary, but plain function pointers have another ABI.
    if (param_elem->kind == T_FN && arg_elem->kind == T_FN &&
        is_closure(param_elem) != is_closure(arg_elem)) {
      return false;
    }
    return types_compatible_ignoring_closure_meta(param_elem, arg_elem);
  }

  if (param_type->kind == T_FN && arg_type->kind == T_FN) {
    return types_compatible_ignoring_closure_meta(param_type->data.T_FN.from,
                                                 arg_type->data.T_FN.from) &&
           types_compatible_ignoring_closure_meta(param_type->data.T_FN.to,
                                                 arg_type->data.T_FN.to) &&
           param_type->is_coroutine_instance == arg_type->is_coroutine_instance;
  }

  return types_match(param_type, arg_type) || types_match(arg_type, param_type);
}

typedef enum {
  PARAM_GENERAL,
  PARAM_AUDIO,
} ParamConstraint;

static void constrain_argument_for_parameter(TICtx *ctx, Type *arg_type,
                                             Type *param_type, Ast *arg_ast,
                                             ParamConstraint mode) {
  // Variadic structural constraint: if the parameter type carries a Variadic
  // template (stored on meta), expand it to match the argument's arity and
  // add a constraint.  This constrains each lambda arg to the template's last
  // param type (e.g. Double) and the result to the template's return type.
  Type *variadic = get_variadic_constraint(param_type);
  if (variadic && arg_type && arg_type->kind == T_FN) {
    // A lambda with a unit parameter — `fn () -> ...` — has no real signal
    // argument. Match it against `Variadic(Double ... -> Double)` as `() ->
    // R` (the void param preserved) rather than forcing the void arg to the
    // template's repeated Double. The param is still a fresh tvar here (it is
    // only constrained to void later), so detect it from the lambda's AST.
    bool arg_has_void_param =
        arg_ast && arg_ast->tag == AST_LAMBDA &&
        arg_ast->data.AST_LAMBDA.params &&
        arg_ast->data.AST_LAMBDA.params->ast->tag == AST_VOID;
    Type *expanded = arg_has_void_param
                         ? extend_variadic_template_void(variadic, arg_type)
                         : extend_variadic_template(variadic, arg_type);
    /* Resolve resource parameters before applying numeric signal defaults. */
    if (expanded && mode == PARAM_AUDIO) {
      Solution solution = {0};
      if (infer_solve(ctx, &solution) != 0) {
        return;
      }
      Type *resolved = apply_subst_to_type(solution.subst, arg_type);
      Type *expected = expanded;
      for (Type *actual = resolved; actual && actual->kind == T_FN &&
           expected && expected->kind == T_FN;
           actual = actual->data.T_FN.to, expected = expected->data.T_FN.to) {
        if (is_pointer_type(actual->data.T_FN.from)) {
          expected->data.T_FN.from = actual->data.T_FN.from;
        }
      }
    }
    if (expanded) {
      // Link the parameter (a tvar carrying the Variadic meta) to the
      // argument so the function's result type tracks the argument. Then
      // structurally constrain the argument to the expanded template, which
      // fixes each lambda parameter and the result to the template's types.
      add_constraint(ctx, param_type, arg_type);
      add_constraint(ctx, arg_type, expanded);
      return;
    }
  }

  bool structurally_compatible =
      types_match(param_type, arg_type) || types_match(arg_type, param_type) ||
      types_compatible_ignoring_closure_meta(param_type, arg_type);
  bool closure_callable_compatible =
      param_type && arg_type && param_type->kind == T_FN &&
      arg_type->kind == T_FN &&
      types_compatible_ignoring_closure_meta(param_type, arg_type);

  if (types_equal(arg_type, param_type) ||
      closure_callable_compatible ||
      structurally_compatible) {
    add_constraint(ctx, arg_type, param_type);
    return;
  }

  if (is_coroutine_type(param_type)) {
    Type *yielded = param_type->data.T_CONS.args[0];
    if (is_list_type(arg_type)) {
      Type *elem = type_of_list(arg_type);
      if (elem) {
        add_constraint(ctx, yielded, elem);
      }
    } else if (is_array_type(arg_type)) {
      add_constraint(ctx, yielded, arg_type->data.T_CONS.args[0]);
    }
  }

  if (is_array_type(param_type) && is_list_type(arg_type)) {
    Type *elem = type_of_list(arg_type);
    if (elem) {
      add_constraint(ctx, param_type->data.T_CONS.args[0], elem);
    }
  }

  TypeList *from_params = t_alloc(sizeof(TypeList));
  from_params->type = arg_type;
  from_params->next = NULL;
  ctx->predicates = predicate_append_applied(ctx->predicates, GenericFrom,
                                             param_type, from_params);
}
Type *handle_closure_constants(Ast *ast, Type *type, TICtx *ctx) {
  if (!is_constant_expr(ast, ctx)) {
    return type;
  }

  int i = 0;
  Type *f = ast->data.AST_APPLICATION.function->type;
  for (; f->kind == T_FN && !is_closure(f); f = f->data.T_FN.to) {
    i++;
  }

  if (ast->data.AST_APPLICATION.len == i) {
    return type;
  }

  // The remaining callable after consuming the constant arguments is itself a
  // closure. We cannot turn it into a plain curried function because it still
  // needs its closure environment at runtime.
  if (is_closure(f)) {
    return type;
  }

  ast->data.AST_APPLICATION.is_curried_with_constants = true;
  Type *result = deep_copy_type(type);
  result->closure_meta = NULL;
  return result;
}

Type *infer_application(Ast *ast, TICtx *ctx) {
  Ast *fn_ast = ast->data.AST_APPLICATION.function;
  size_t nargs = ast->data.AST_APPLICATION.len;

  Type *fn_type = infer_expr(fn_ast, ctx);

  if (!fn_type) {
    return NULL;
  }

  if (is_identifier_named(fn_ast, "cor_zip_struct")) {
    return infer_cor_zip_struct_application(ast, ctx);
  }

  size_t module_type_arg_count = 0;
  Type *current = fn_type;
  ModuleTypeMeta *module_meta = get_module_type_meta(fn_type);
  if (module_meta && module_meta->num_type_params > 0) {
    module_type_arg_count = (size_t)module_meta->num_type_params;
    if (nargs < module_type_arg_count) {
      return type_error(ast, "Not enough module type arguments");
    }

    Subst *module_subst = NULL;
    for (size_t i = 0; i < module_type_arg_count; i++) {
      Type *resolved_arg_type =
          infer_module_type_arg(ast->data.AST_APPLICATION.args + i, ctx);
      if (!resolved_arg_type) {
        return NULL;
      }
      Type *param_type = module_meta->type_params[i];
      if (!param_type || param_type->kind != T_VAR) {
        return type_error(ast->data.AST_APPLICATION.args + i,
                          "Invalid module type parameter");
      }
      module_subst = subst_table_extend(module_subst,
                                        param_type->data.T_VAR.id,
                                        resolved_arg_type);
    }
    current = apply_subst_to_type(module_subst, deep_copy_type(fn_type));
  }

  int expected_args_len = fn_type_args_len(current);

  size_t runtime_nargs = nargs - module_type_arg_count;
  Type *arg_types[runtime_nargs > 0 ? runtime_nargs : 1];
  for (size_t i = module_type_arg_count; i < nargs; i++) {
    current = callable_view(current);

    Type *arg_type = infer_expr(ast->data.AST_APPLICATION.args + i, ctx);
    arg_types[i - module_type_arg_count] = arg_type;
    if (!arg_type)
      return NULL;

    if (current->kind == T_FN) {
      Type *param_type = current->data.T_FN.from;
      // A void (unit) parameter — `fn () -> ...` — denotes a function that
      // takes no real argument. When such a function is applied to an
      // argument (a common trigger idiom like `trig 0`), the argument is
      // ignored rather than constrained against `()`, which would otherwise
      // spuriously require `From((), [arg])`.
      if (param_type->kind != T_VOID) {
        constrain_argument_for_parameter(ctx, arg_type, param_type,
                                         ast->data.AST_APPLICATION.args + i,
                                         is_identifier_named(fn_ast, "Audio")
                                             ? PARAM_AUDIO : PARAM_GENERAL);
      }
      current = current->data.T_FN.to;
    } else {
      // function position has too few params / is not a function
      Type *result = next_tvar();
      Type *expected = type_fn(arg_type, result);
      add_constraint(ctx, current, expected);
      current = result;
    }
  }
  if (current->kind == T_MODULE && runtime_nargs == 0 &&
      module_type_arg_count > 0) {
    return current;
  }
  if (expected_args_len > (int)runtime_nargs) {
    Type **_arg_types = t_alloc(sizeof(Type *) * runtime_nargs);
    memcpy(_arg_types, arg_types, sizeof(Type *) * runtime_nargs);
    Type *closure_meta = create_tuple_type(runtime_nargs, _arg_types);
    current = deep_copy_type(current);
    current->closure_meta = closure_meta;
  }

  if (current->kind == T_FN) {
    return handle_closure_constants(ast, current, ctx);
  } else {
    return current;
  }
}
