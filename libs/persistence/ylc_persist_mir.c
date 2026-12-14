#include "ylc_persist.h"

#include "backend_llvm/lib_registry.h"
#include "mir/mir.h"
#include "types/builtins.h"
#include "types/type.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

static Type *fn_type(MirArena *arena, Type **params, size_t count, Type *ret) {
  Type *type = ret;
  for (size_t i = count; i > 0; --i) {
    Type *next = mir_arena_alloc(arena, sizeof(*next), __alignof__(*next));
    if (!next) {
      return NULL;
    }
    memset(next, 0, sizeof(*next));
    next->kind = T_FN;
    next->data.T_FN.from = params[i - 1];
    next->data.T_FN.to = type;
    type = next;
  }
  return type;
}

static uint64_t hash_bytes(uint64_t hash, const void *data, size_t size) {
  const unsigned char *bytes = data;
  for (size_t i = 0; i < size; ++i) {
    hash ^= bytes[i];
    hash *= UINT64_C(1099511628211);
  }
  return hash;
}

static uint64_t key_for(const Ast *app) {
  uint64_t hash = UINT64_C(1469598103934665603);
  if (!app || !app->loc_info) {
    return hash;
  }

  const loc_info *loc = app->loc_info;
  if (loc->src_file) {
    hash = hash_bytes(hash, loc->src_file, strlen(loc->src_file));
  }
  hash = hash_bytes(hash, &loc->absolute_offset, sizeof(loc->absolute_offset));
  hash = hash_bytes(hash, &loc->line, sizeof(loc->line));
  return hash_bytes(hash, &loc->col, sizeof(loc->col));
}

static int32_t element_size(Type *type) {
  if (!type) {
    return 0;
  }

  switch (type->kind) {
  case T_INT:
    return sizeof(int32_t);
  case T_UINT64:
    return sizeof(uint64_t);
  case T_NUM:
    return sizeof(double);
  case T_CHAR:
  case T_BOOL:
    return 1;
  default:
    return 0;
  }
}

static MirValueId persist_handler(MirBuilder *builder, Ast *app, MirCtx *ctx,
                                  MirBuiltinSymbol *symbol) {
  (void)symbol;
  if (!builder || !app || app->tag != AST_APPLICATION ||
      app->data.AST_APPLICATION.len != 1) {
    return MIR_NO_VALUE;
  }

  Ast *value = app->data.AST_APPLICATION.args;
  if (!is_array_type(value->type) || !is_array_type(app->type) ||
      !value->type->data.T_CONS.args ||
      value->type->data.T_CONS.num_args != 1) {
    fprintf(stderr, "persist expects an Array\n");
    return MIR_NO_VALUE;
  }

  int32_t size = element_size(value->type->data.T_CONS.args[0]);
  if (size <= 0) {
    fprintf(stderr, "persist expects an array of flat values\n");
    return MIR_NO_VALUE;
  }

  MirValueId defaults = mir_expr(builder, value, ctx);
  MirValueId key = mir_const_uint64(builder, &t_uint64, app, key_for(app));
  MirValueId stride = mir_const_int(builder, &t_int, app, size);
  Type *params[] = {&t_uint64, value->type, &t_int};
  Type *type = fn_type(builder->fn->arena, params, 3, app->type);
  MirFunction *fn = type ? mir_program_add_extern_function(
                              builder->program, "ylc_persist_active_array",
                              type, app)
                         : NULL;
  MirValueId call = fn ? mir_fn_ref(builder, type, app, fn) : MIR_NO_VALUE;
  if (defaults == MIR_NO_VALUE || key == MIR_NO_VALUE ||
      stride == MIR_NO_VALUE || call == MIR_NO_VALUE) {
    return MIR_NO_VALUE;
  }

  MirValueId args[] = {key, defaults, stride};
  return mir_call_value(builder, app->type, app, call, type, args, 3);
}

static MirValueId persist_named_handler(MirBuilder *builder, Ast *app,
                                        MirCtx *ctx,
                                        MirBuiltinSymbol *symbol) {
  (void)symbol;
  if (!builder || !app || app->tag != AST_APPLICATION ||
      app->data.AST_APPLICATION.len != 2) {
    return MIR_NO_VALUE;
  }

  Ast *key = app->data.AST_APPLICATION.args;
  Ast *value = key + 1;
  if (!is_string_type(key->type)) {
    fprintf(stderr, "persist_named expects a String key\n");
    return MIR_NO_VALUE;
  }
  if (!is_array_type(value->type) || !is_array_type(app->type) ||
      !value->type->data.T_CONS.args ||
      value->type->data.T_CONS.num_args != 1) {
    fprintf(stderr, "persist_named expects an Array\n");
    return MIR_NO_VALUE;
  }

  int32_t size = element_size(value->type->data.T_CONS.args[0]);
  if (size <= 0) {
    fprintf(stderr, "persist_named expects an array of flat values\n");
    return MIR_NO_VALUE;
  }

  MirValueId key_value = mir_expr(builder, key, ctx);
  MirValueId defaults = mir_expr(builder, value, ctx);
  MirValueId stride = mir_const_int(builder, &t_int, app, size);
  Type *params[] = {&t_string, value->type, &t_int};
  Type *type = fn_type(builder->fn->arena, params, 3, app->type);
  MirFunction *fn = type ? mir_program_add_extern_function(
                              builder->program,
                              "ylc_persist_active_array_named", type, app)
                         : NULL;
  MirValueId call = fn ? mir_fn_ref(builder, type, app, fn) : MIR_NO_VALUE;
  if (key_value == MIR_NO_VALUE || defaults == MIR_NO_VALUE ||
      stride == MIR_NO_VALUE || call == MIR_NO_VALUE) {
    return MIR_NO_VALUE;
  }

  MirValueId args[] = {key_value, defaults, stride};
  return mir_call_value(builder, app->type, app, call, type, args, 3);
}

// Use the calling module's path even when launched from another directory.
static MirValueId local_blob_path(MirBuilder *builder, Ast *app, MirCtx *ctx,
                                  MirBuiltinSymbol *symbol) {
  (void)ctx;
  (void)symbol;
  if (!app || !app->loc_info || !app->loc_info->src_file) {
    return MIR_NO_VALUE;
  }

  const char *source = app->loc_info->src_file;
  const char *ext = strrchr(source, '.');
  size_t len = ext && strcmp(ext, ".ylc") == 0 ? (size_t)(ext - source)
                                               : strlen(source);
  const char *path = mir_arena_printf(builder->fn->arena, "%.*s.blob",
                                      (int)len, source);
  return mir_const_string(builder, &t_string, app, path, strlen(path));
}

static void register_persist(MirProgram *program, MirCtx *ctx) {
  (void)ctx;
  TypeEnv path_env = {.name = "local_blob_path"};
  mir_register_builtin(program, &path_env, local_blob_path,
                       MIR_BUILTIN_SYMBOL_EXTENSION, NULL, 0, MIR_RESULT_NONE);

  TypeEnv env = {.name = "persist"};
  mir_register_builtin(program, &env, persist_handler,
                       MIR_BUILTIN_SYMBOL_EXTENSION,
                       (const MirOperandUse[]){MIR_OPERAND_USE_BORROW}, 1,
                       MIR_RESULT_BORROWED);

  TypeEnv named_env = {.name = "persist_named"};
  mir_register_builtin(
      program, &named_env, persist_named_handler, MIR_BUILTIN_SYMBOL_EXTENSION,
      (const MirOperandUse[]){MIR_OPERAND_USE_BORROW, MIR_OPERAND_USE_BORROW},
      2, MIR_RESULT_BORROWED);
}

__attribute__((constructor)) static void ylc_persist_init(void) {
  ylc_register_mir_program_init(register_persist);
}
