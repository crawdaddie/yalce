#include "mir_traits.h"
#include "types/builtins.h"
#include <stdio.h>
#include <string.h>

#define FROM_PREFIX "from_"

static bool type_matches(Type *left, Type *right) {
  return types_equal(left, right) || types_match(left, right) ||
         types_match(right, left);
}

static TypeEnv *from_method(TypeClass *instance, Type *source) {
  if (!instance || !instance->module || instance->module->kind != T_MODULE) {
    return NULL;
  }

  for (TypeEnv *entry = instance->module->data.T_MODULE.env; entry;
       entry = entry->next) {
    Type *type = entry->type;
    if (!entry->name || strncmp(entry->name, FROM_PREFIX,
                                strlen(FROM_PREFIX)) != 0 ||
        !type || type->kind != T_FN) {
      continue;
    }
    if (type_matches(type->data.T_FN.from, source)) {
      return entry;
    }
  }

  return NULL;
}

static bool has_method_name(const char *name, const char *method) {
  if (!name || !method) {
    return false;
  }

  size_t name_len = strlen(name);
  size_t method_len = strlen(method);
  if (name_len < method_len) {
    return false;
  }

  const char *suffix = name + name_len - method_len;
  return strcmp(suffix, method) == 0 &&
         (suffix == name || suffix[-1] == '.');
}

static MirFunction *find_method(MirProgram *program, TypeEnv *method,
                                Type *source, Type *target) {
  if (!program || !method) {
    return NULL;
  }

  for (size_t i = 0; i < program->functions.len; i++) {
    MirFunction *fn = program->functions.items[i];
    Type *type = fn ? fn->type : NULL;
    if (!fn || !has_method_name(fn->name, method->name) || !type ||
        type->kind != T_FN) {
      continue;
    }
    if (type_matches(type->data.T_FN.from, source) &&
        type_matches(type->data.T_FN.to, target)) {
      return fn;
    }
  }

  return NULL;
}

static MirValueId trait_error(MirBuilder *builder, Ast *origin,
                              const char *message) {
  if (builder && builder->program) {
    builder->program->had_error = true;
  }

  fprintf(stderr, "MIR Error: %s ", message);
  print_location(origin);
  return MIR_NO_VALUE;
}

MirValueId mir_trait_impl(MirBuilder *builder, Ast *ast, MirCtx *ctx) {
  if (!builder || !ast || ast->tag != AST_TRAIT_IMPL || !ctx) {
    return MIR_NO_VALUE;
  }

  Ast *module = ast->data.AST_TRAIT_IMPL.impl;
  if (!module || module->tag != AST_MODULE ||
      !module->data.AST_LAMBDA.body) {
    return trait_error(builder, ast, "trait implementation is not a module");
  }

  // Trait methods are resolved through the instance, not module exports.
  MIR_STACK_ALLOC_CTX_PUSH(methods, builder, ctx)
  methods.export_bindings = false;
  size_t first = builder->program->functions.len;
  MirValueId body = mir_expr(builder, module->data.AST_LAMBDA.body, &methods);
  if (body == MIR_NO_VALUE) {
    return MIR_NO_VALUE;
  }

  // Imported callers can request a conversion after the owner has compiled.
  for (size_t i = first; i < builder->program->functions.len; i++) {
    MirFunction *fn = builder->program->functions.items[i];
    for (TypeEnv *e = ast->type->data.T_MODULE.env; e; e = e->next) {
      if (has_method_name(fn->name, e->name)) {
        fn->metadata.trait_method = true;
        break;
      }
    }
  }

  return mir_const_void(builder, &t_void, ast);
}

MirValueId mir_from_value(MirBuilder *builder, Ast *origin, MirValueId value,
                          Type *source, Type *target) {
  if (!builder || !builder->program || value == MIR_NO_VALUE || !source ||
      !target || type_matches(source, target)) {
    return value;
  }

  TypeList params = {.type = source, .next = NULL};
  TypeClass *instance =
      get_typeclass_instance(target, TYPE_NAME_TYPECLASS_FROM, &params);
  if (!instance) {
    return value;
  }

  // Built-in From Int uses a primitive cast instead of a module method.
  if (source->kind == T_INT && target->kind == T_NUM) {
    return mir_primitive_cast(builder, source, target, origin, value);
  }

  TypeEnv *method = from_method(instance, source);
  if (!method) {
    return value;
  }

  MirFunction *fn = find_method(builder->program, method, source, target);
  if (!fn) {
    return trait_error(builder, origin, "From method was not lowered");
  }

  MirValueId callee = mir_fn_ref(builder, fn->type, origin, fn);
  MirValueId args[] = {value};
  return mir_call_value(builder, target, origin, callee, fn->type, args, 1);
}
