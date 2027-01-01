/*
 * MIR construction, lowering helpers, serialization, and textual dumping.
 *
 * This file builds the MIR IR from the AST (mir_expr / mir_emit_* / mir_*
 * wrappers), provides the instruction builders and block/terminator setters,
 * the operand visitor and rewriter (mir_instr_for_each_operand /
 * mir_instr_rewrite_operands), the textual dumper (dump_instr), and program
 * serialization. It is the MIR layer the Perceus pass (mir_perceus.c) and the
 * escape analysis (mir_escape.c) build on: they consume and rewrite the MIR
 * produced here, and the lowering turns the result into LLVM IR.
 *
 * RC-relevant pieces in this file:
 *   - mir_op_kind_name / dump_instr: print dup/drop/drop-reuse markers.
 *   - mir_construct_for_each_operand / mir_rewrite_construct_operands:
 *     expose the reuse_token of a list cons to liveness/rewrite.
 *   - mir_emit_construct* reuse_token init (default MIR_NO_VALUE).
 *   - mir_function_find_def_instr: used by the lowering to skip RC markers on
 *     constant operands.
 */
#include "./mir.h"
#include "backend_llvm/lib_registry.h"
#include "config.h"
#include "escape_analysis.h"
#include "format_utils.h"
#include "ht.h"
#include "mir_traits.h"
#include "modules.h"
#include "serde.h"
#include "types/builtins.h"
#include "types/inference.h"
#include "types/type_ser.h"
#include <ctype.h>
#include <inttypes.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

#define MIR_ARENA_DEFAULT_BLOCK_SIZE 32768
#define MIR_ALIGNOF(T) __alignof__(T)

// Monotonic generation counter, bumped at the start of each mir_build_program.
// mir_symbol_new stamps symbols with the current value; lookups compare a
// symbol's generation against the program it's resolved in so that
// id-keyed symbols (MIR_SYMBOL_VALUE / FUNCTION) bound in a prior
// MirProgram are skipped in favor of name-keyed symbols (MIR_SYMBOL_GLOBAL)
// that re-resolve fresh in the current program. This is what lets the
// persistent top-level MIR scope carry names across REPL inputs without
// leaking stale program-relative ids.
static unsigned mir_current_generation = 0;

void print_type_to_stream(Type *t, FILE *stream);

static Type *mir_closure_callable_type(MirArena *arena, Type *closure_type);
static MirFunction *mir_program_find_function_by_name(MirProgram *program,
                                                      const char *name);
MirSymbol *mir_resolve_ast_symbol(MirBuilder *builder, Ast *ast, MirCtx *ctx);
MirValueId mir_expr(MirBuilder *builder, Ast *ast, MirCtx *ctx);
static bool mir_tail_expr(MirBuilder *builder, Ast *ast, MirCtx *ctx);
static bool mir_tail_self_application(MirBuilder *builder, Ast *ast,
                                      MirCtx *ctx);

static void mir_builder_error_at(MirBuilder *builder, Ast *origin,
                                 const char *fmt, ...) {
  if (!builder || !builder->program || builder->program->had_error) {
    return;
  }

  builder->program->had_error = true;
  va_list args;
  va_start(args, fmt);
  fputs("MIR Error: ", stderr);
  vfprintf(stderr, fmt, args);
  va_end(args);
  fputc(' ', stderr);
  if (origin) {
    print_location(origin);
  } else {
    fputc('\n', stderr);
  }
}

static size_t align_forward(size_t value, size_t align) {
  size_t mask = align - 1;
  return (value + mask) & ~mask;
}

static MirArenaBlock *mir_arena_new_block(size_t capacity) {
  MirArenaBlock *block = malloc(sizeof(MirArenaBlock) + capacity);
  if (!block) {
    return NULL;
  }
  block->next = NULL;
  block->used = 0;
  block->capacity = capacity;
  return block;
}

MirArena *mir_arena_create(void) {
  MirArena *arena = malloc(sizeof(MirArena));
  if (!arena) {
    return NULL;
  }
  arena->blocks = NULL;
  arena->default_block_size = MIR_ARENA_DEFAULT_BLOCK_SIZE;
  return arena;
}

void mir_arena_destroy(MirArena *arena) {
  if (!arena) {
    return;
  }

  MirArenaBlock *block = arena->blocks;
  while (block) {
    MirArenaBlock *next = block->next;
    free(block);
    block = next;
  }
  free(arena);
}

void *mir_arena_alloc(MirArena *arena, size_t size, size_t align) {
  if (!arena) {
    return NULL;
  }
  if (size == 0) {
    size = 1;
  }
  if (align < sizeof(void *)) {
    align = sizeof(void *);
  }

  MirArenaBlock *block = arena->blocks;
  if (block) {
    size_t aligned = align_forward(block->used, align);
    if (aligned + size <= block->capacity) {
      void *ptr = block->data + aligned;
      block->used = aligned + size;
      return ptr;
    }
  }

  size_t capacity = arena->default_block_size;
  size_t min_capacity = size + align;
  if (capacity < min_capacity) {
    capacity = align_forward(min_capacity, align);
  }

  block = mir_arena_new_block(capacity);
  if (!block) {
    return NULL;
  }
  block->next = arena->blocks;
  arena->blocks = block;

  size_t aligned = align_forward(block->used, align);
  void *ptr = block->data + aligned;
  block->used = aligned + size;
  return ptr;
}

char *mir_arena_strndup(MirArena *arena, const char *str, size_t len) {
  if (!str) {
    return NULL;
  }

  char *copy = mir_arena_alloc(arena, len + 1, MIR_ALIGNOF(char));
  if (!copy) {
    return NULL;
  }
  memcpy(copy, str, len);
  copy[len] = '\0';
  return copy;
}

char *mir_arena_strdup(MirArena *arena, const char *str) {
  return str ? mir_arena_strndup(arena, str, strlen(str)) : NULL;
}

char *mir_arena_printf(MirArena *arena, const char *fmt, ...) {
  if (!arena || !fmt) {
    return NULL;
  }

  va_list args;
  va_start(args, fmt);

  va_list measure_args;
  va_copy(measure_args, args);
  int len = vsnprintf(NULL, 0, fmt, measure_args);
  va_end(measure_args);

  if (len < 0) {
    va_end(args);
    return NULL;
  }

  char *str = mir_arena_alloc(arena, (size_t)len + 1, MIR_ALIGNOF(char));
  if (!str) {
    va_end(args);
    return NULL;
  }

  vsnprintf(str, (size_t)len + 1, fmt, args);
  va_end(args);
  return str;
}

static void *mir_vec_grow(MirArena *arena, void *items, size_t len, size_t *cap,
                          size_t elem_size, size_t align, size_t min_cap) {
  size_t new_cap = *cap ? *cap * 2 : 4;
  while (new_cap < min_cap) {
    new_cap *= 2;
  }

  void *new_items = mir_arena_alloc(arena, elem_size * new_cap, align);
  if (!new_items) {
    return NULL;
  }
  if (items && len > 0) {
    memcpy(new_items, items, elem_size * len);
  }

  *cap = new_cap;
  return new_items;
}

#define MIR_VEC_PUSH(arena, vec, T, value)                                     \
  do {                                                                         \
    if ((vec)->len == (vec)->cap) {                                            \
      (vec)->items =                                                           \
          mir_vec_grow((arena), (vec)->items, (vec)->len, &(vec)->cap,         \
                       sizeof(T), MIR_ALIGNOF(T), (vec)->len + 1);             \
    }                                                                          \
    if ((vec)->items) {                                                        \
      (vec)->items[(vec)->len++] = (value);                                    \
    }                                                                          \
  } while (0)

void mir_value_id_vec_push(MirArena *arena, MirValueIdVec *vec,
                           MirValueId value) {
  if (!arena || !vec) {
    return;
  }

  MIR_VEC_PUSH(arena, vec, MirValueId, value);
}

void mir_phi_incoming_vec_push(MirArena *arena, MirPhiIncomingVec *vec,
                               MirPhiIncoming value) {
  if (!arena || !vec) {
    return;
  }

  MIR_VEC_PUSH(arena, vec, MirPhiIncoming, value);
}

void mir_operand_use_vec_push(MirArena *arena, MirOperandUseVec *vec,
                              MirOperandUse value) {
  if (!arena || !vec) {
    return;
  }

  MIR_VEC_PUSH(arena, vec, MirOperandUse, value);
}

static void mir_string_vec_push(MirArena *arena, MirStringVec *vec,
                                const char *value) {
  if (!arena || !vec) {
    return;
  }

  MIR_VEC_PUSH(arena, vec, const char *, value);
}

static MirResultOwnership mir_default_result_ownership(Type *type) {
  Type *result_type = type && type->kind == T_FN ? fn_return_type(type) : type;
  if (!result_type || result_type->kind == T_VOID) {
    return MIR_RESULT_NONE;
  }
  return MIR_RESULT_OWNED;
}

static MirOperandUse mir_default_param_use(const char *name, Type *type) {
  if ((name && strcmp(name, "$env") == 0) || (type && type->kind == T_VOID)) {
    return MIR_OPERAND_USE_BORROW;
  }
  return MIR_OPERAND_USE_CONSUME;
}

static void mir_fn_summary_init(MirArena *arena, MirFnSummary *summary,
                                Type *type) {
  if (!summary) {
    return;
  }

  *summary = (MirFnSummary){
      .param_uses = {0},
      .result = mir_default_result_ownership(type),
  };

  for (Type *cursor = type; cursor && cursor->kind == T_FN;
       cursor = cursor->data.T_FN.to) {
    mir_operand_use_vec_push(
        arena, &summary->param_uses,
        mir_default_param_use(NULL, cursor->data.T_FN.from));
  }
}

static MirFnSummary *mir_fn_summary_copy(MirArena *arena,
                                         const MirFnSummary *source) {
  if (!arena || !source) {
    return NULL;
  }

  MirFnSummary *copy =
      mir_arena_alloc(arena, sizeof(MirFnSummary), MIR_ALIGNOF(MirFnSummary));
  if (!copy) {
    return NULL;
  }

  *copy = (MirFnSummary){
      .param_uses = {0},
      .result = source->result,
  };
  for (size_t i = 0; i < source->param_uses.len; i++) {
    mir_operand_use_vec_push(arena, &copy->param_uses,
                             source->param_uses.items[i]);
  }
  return copy;
}

static MirFnSummary *mir_fn_summary_from_type(MirArena *arena, Type *type) {
  if (!arena || !type || type->kind != T_FN) {
    return NULL;
  }

  MirFnSummary *summary =
      mir_arena_alloc(arena, sizeof(MirFnSummary), MIR_ALIGNOF(MirFnSummary));
  if (!summary) {
    return NULL;
  }
  mir_fn_summary_init(arena, summary, type);
  return summary;
}

static MirFnSummary *mir_callable_summary_from_type(MirArena *arena,
                                                    Type *type) {
  if (!arena || !type || type->kind != T_FN) {
    return NULL;
  }

  bool closure = is_closure(type) && type->closure_meta;
  Type *callable_type = closure ? mir_closure_callable_type(arena, type) : type;
  MirFnSummary *summary = mir_fn_summary_from_type(arena, callable_type);
  if (closure && summary && summary->param_uses.len > 0 &&
      summary->param_uses.items) {
    summary->param_uses.items[0] = MIR_OPERAND_USE_BORROW;
  }
  return summary;
}

static const MirFnSummary *mir_value_callable_summary(MirFunction *fn,
                                                      MirValueId value) {
  if (!fn || value == MIR_NO_VALUE || value >= fn->values.len) {
    return NULL;
  }
  return fn->values.items[value].callable_summary;
}

static void
mir_function_set_value_callable_summary(MirFunction *fn, MirValueId value,
                                        const MirFnSummary *summary) {
  if (!fn || value == MIR_NO_VALUE || value >= fn->values.len) {
    return;
  }
  fn->values.items[value].callable_summary =
      mir_fn_summary_copy(fn->arena, summary);
}

void mir_instr_vec_push(MirArena *arena, MirInstrVec *vec, MirInstr value) {
  if (!arena || !vec) {
    return;
  }

  MIR_VEC_PUSH(arena, vec, MirInstr, value);
}

static void *mir_ht_alloc(void *ctx, size_t size, size_t align) {
  return mir_arena_alloc(ctx, size, align);
}

// Persistent (malloc-backed) allocator for the top-level MIR scope, so the
// root frame's ht and the symbols bound into it outlive any single
// MirProgram. Lets the REPL thread the same root frame across compile
// calls; mir_build_program honors a caller-supplied ctx->frame. Nested
// scopes keep using the program arena (they're unreachable once their
// program is destroyed), so only the root path passes NULL here.
static void *mir_ht_alloc_persistent(void *ctx, size_t size, size_t align) {
  return malloc(size ? size : 1);
}

static void mir_ht_free_persistent(void *ctx, void *ptr) { free(ptr); }

void mir_stack_frame_init(MirArena *arena, ht *table, MirStackFrame *frame,
                          MirStackFrame *next) {
  if (!table || !frame) {
    return;
  }

  if (arena) {
    ht_init_with_allocator(
        table,
        (ht_allocator){.alloc = mir_ht_alloc, .free = NULL, .ctx = arena});
  } else {
    // NULL arena => persistent (malloc-backed) root frame.
    ht_init_with_allocator(table,
                           (ht_allocator){.alloc = mir_ht_alloc_persistent,
                                          .free = mir_ht_free_persistent,
                                          .ctx = NULL});
  }
  *frame = (MirStackFrame){.table = table, .next = next};
}

ht *mir_durable_builtins_create(void) {
  ht *table = malloc(sizeof(ht));
  if (!table) {
    return NULL;
  }
  ht_init_with_allocator(table, (ht_allocator){.alloc = mir_ht_alloc_persistent,
                                               .free = mir_ht_free_persistent,
                                               .ctx = NULL});
  return table;
}

void mir_durable_builtins_destroy(ht *table) {
  if (!table) {
    return;
  }
  ht_destroy(table);
  free(table);
}

static MirSymbol *mir_symbol_new(MirArena *arena, MirSymbolKind kind,
                                 Type *type, Ast *origin,
                                 MirModuleId owner_module) {
  // NULL arena => persistent (malloc-backed) symbol, for top-level scope
  // entries that must outlive any single MirProgram (see
  // mir_stack_frame_init). Nested symbols keep using the program arena.
  MirSymbol *symbol;
  if (arena) {
    symbol = mir_arena_alloc(arena, sizeof(MirSymbol), MIR_ALIGNOF(MirSymbol));
  } else {
    symbol = malloc(sizeof(MirSymbol));
  }
  if (!symbol) {
    return NULL;
  }
  memset(symbol, 0, sizeof(*symbol));
  symbol->kind = kind;
  symbol->type = type;
  symbol->origin = origin;
  symbol->owner_module = owner_module;
  symbol->as.value = MIR_NO_VALUE;
  symbol->global_value = MIR_NO_VALUE;
  symbol->global_slot = -1;
  symbol->generation = mir_current_generation;
  return symbol;
}

bool mir_ctx_bind_symbol(MirCtx *ctx, const char *name, MirSymbol *symbol) {
  if (!ctx || !ctx->frame || !ctx->frame->table || !name || !symbol) {
    return false;
  }
  return ht_set(ctx->frame->table, name, symbol) != NULL;
}

bool mir_ctx_bind_value(MirCtx *ctx, const char *name, MirValueId value) {
  if (!ctx || !ctx->frame || !ctx->frame->table || !name ||
      value == MIR_NO_VALUE) {
    return false;
  }

  MirArena *arena = ctx->frame->table->allocator.ctx;
  MirSymbol *symbol =
      mir_symbol_new(arena, MIR_SYMBOL_VALUE, NULL, NULL, ctx->current_module);
  if (!symbol) {
    return false;
  }
  symbol->as.value = value;
  return mir_ctx_bind_symbol(ctx, name, symbol);
}

// Resolve the allocator arena for the current MIR scope. The root frame's
// ht is malloc-backed (allocator.ctx == NULL), so top-level symbols get
// mir_symbol_new(NULL, ...) -> malloc and survive mir_program_destroy.
// Nested scopes use the program arena (allocator.ctx != NULL) and die with
// their program. Callers that bind at top level should pass this instead
// of builder->program->arena so persistence follows the frame, not the
// program.
static MirArena *mir_scope_arena(MirCtx *ctx) {
  if (ctx && ctx->frame && ctx->frame->table) {
    return ctx->frame->table->allocator.ctx;
  }
  return NULL;
}

static const char *mir_scope_strdup(MirCtx *ctx, const char *str) {
  if (!str) {
    return NULL;
  }
  MirArena *arena = mir_scope_arena(ctx);
  return arena ? mir_arena_strdup(arena, str) : strdup(str);
}

bool mir_ctx_bind_custom_symbol(MirCtx *ctx, const char *name, Type *type,
                                Ast *origin, MirCustomSymbolHandler handler,
                                void *data) {
  if (!ctx || !name || !handler) {
    return false;
  }

  MirSymbol *symbol = mir_symbol_new(mir_scope_arena(ctx), MIR_SYMBOL_CUSTOM,
                                     type, origin, ctx->current_module);
  if (!symbol) {
    return false;
  }
  symbol->as.custom.handler = handler;
  symbol->as.custom.data = data;
  return mir_ctx_bind_symbol(ctx, name, symbol);
}

static const char *mir_import_name_from_path(MirArena *arena,
                                             const char *path) {
  if (!arena || !path) {
    return NULL;
  }

  const char *base = strrchr(path, '/');
  base = base ? base + 1 : path;
  size_t len = strlen(base);
  static const char suffix[] = ".ylc";
  size_t suffix_len = sizeof(suffix) - 1;
  if (len > suffix_len && strcmp(base + len - suffix_len, suffix) == 0) {
    len -= suffix_len;
  }
  return mir_arena_strndup(arena, base, len);
}

// Resolve the durable arena for top-level function bodies. Walks to the
// root frame and returns its durable_arena (set by the REPL session).
// Returns NULL when there is no durable arena (e.g. one-shot `mir()`
// compilation), in which case functions allocate from the program arena.
static MirArena *mir_durable_arena(MirCtx *ctx) {
  if (!ctx) {
    return NULL;
  }
  for (MirStackFrame *frame = ctx->frame; frame; frame = frame->next) {
    if (!frame->next) {
      return frame->durable_arena;
    }
  }
  return NULL;
}

static MirArena *mir_function_arena(MirBuilder *builder, MirCtx *ctx) {
  MirArena *durable = mir_durable_arena(ctx);
  if (durable) {
    return durable;
  }

  if (ylc_config.interactive_mode && builder && builder->program) {
    return builder->program->durable_arena;
  }
  return NULL;
}

// Allocate the next global storage slot for a durable top-level global
// from the root frame's monotonic counter. Returns -1 when there is no
// persistent root frame (one-shot compilation); the lowering then falls
// back to a module-local per-name LLVM global.
static int mir_durable_alloc_global_slot(MirCtx *ctx) {
  if (!ctx) {
    return -1;
  }
  for (MirStackFrame *frame = ctx->frame; frame; frame = frame->next) {
    if (!frame->next) {
      if (frame->durable_arena) {
        return frame->global_slot_counter++;
      }
      return -1;
    }
  }
  return -1;
}

bool mir_ctx_lookup_value(MirCtx *ctx, const char *name, MirValueId *out) {
  if (!ctx || !name) {
    return false;
  }

  for (MirStackFrame *frame = ctx->frame; frame; frame = frame->next) {
    if (!frame->table) {
      continue;
    }
    MirSymbol *symbol = ht_get(frame->table, name);
    // Skip id-keyed entries bound in a prior MirProgram: their id is a
    // program-relative value that's stale here. The durable global name
    // is resolved separately by mir_identifier -> mir_ctx_lookup_symbol,
    // which emits a fresh global_load in the current program.
    if (symbol && symbol->generation == mir_current_generation) {
      if (symbol->kind == MIR_SYMBOL_VALUE &&
          symbol->as.value != MIR_NO_VALUE) {
        if (out) {
          *out = symbol->as.value;
        }
        return true;
      }
      // A MIR_SYMBOL_GLOBAL may carry a program-local value attached
      // by mir_bind_identifier for same-input use (e.g. a curried
      // binding referenced later in the same scope). That SSA id is
      // only valid in the function that defined it; separate generated
      // functions opt into global_load materialization instead.
      if (symbol->kind == MIR_SYMBOL_GLOBAL &&
          symbol->global_value != MIR_NO_VALUE && !ctx->prefer_global_loads) {
        if (out) {
          *out = symbol->global_value;
        }
        return true;
      }
    }
  }
  return false;
}

static bool mir_bind_identifier(MirCtx *ctx, Ast *binding, MirValueId value) {
  if (!binding || binding->tag != AST_IDENTIFIER ||
      ast_is_placeholder_id(binding)) {
    return false;
  }
  const char *name = binding->data.AST_IDENTIFIER.value;
  // If a durable MIR_SYMBOL_GLOBAL already occupies this name in the
  // current frame (bound just before the value bind by
  // mir_export_expr_binding), attach the program-local value to it
  // rather than creating a separate MIR_SYMBOL_VALUE that would
  // clobber the global. Same-input references resolve the value via
  // mir_ctx_lookup_value (reading symbol->global_value); cross-input
  // references fall through to the global name.
  if (ctx && ctx->frame && ctx->frame->table) {
    MirSymbol *existing = ht_get(ctx->frame->table, name);
    if (existing && existing->kind == MIR_SYMBOL_CUSTOM) {
      existing->generation = mir_current_generation;
      return true;
    }
    if (existing && existing->kind == MIR_SYMBOL_GLOBAL) {
      existing->global_value = value;
      existing->generation = mir_current_generation;
      return true;
    }
  }
  return mir_ctx_bind_value(ctx, name, value);
}

static Type *mir_tuple_field_type(Type *type, size_t index) {
  if (!type || !(type->kind == T_CONS || type->kind == T_SUM) ||
      !type->data.T_CONS.args || index >= (size_t)type->data.T_CONS.num_args) {
    return NULL;
  }
  return type->data.T_CONS.args[index];
}

static Type *mir_record_access_type_view(Type *type) {
  if (type && type->kind == T_RECURSIVE_REF &&
      type->data.T_RECURSIVE_REF.decl &&
      type->data.T_RECURSIVE_REF.decl->type) {
    return type->data.T_RECURSIVE_REF.decl->type;
  }
  return type;
}

static Type *mir_sum_constructor_by_name(Type *sum_type, const char *name,
                                         int *idx) {
  if (idx) {
    *idx = -1;
  }
  if (!sum_type || sum_type->kind != T_SUM || !name ||
      !sum_type->data.T_CONS.args) {
    return NULL;
  }

  for (int i = 0; i < sum_type->data.T_CONS.num_args; i++) {
    Type *constructor = sum_type->data.T_CONS.args[i];
    if (constructor &&
        (constructor->kind == T_CONS || constructor->kind == T_SUM) &&
        constructor->data.T_CONS.name &&
        CHARS_EQ(constructor->data.T_CONS.name, name)) {
      if (idx) {
        *idx = i;
      }
      return constructor;
    }
  }

  return NULL;
}

static bool mir_is_list_cons_pattern(Ast *pattern);
static bool mir_lower_pattern_to_cfg(MirBuilder *builder, MirCtx *ctx,
                                     Ast *pattern, MirValueId value,
                                     Type *value_type, MirBlockId success_block,
                                     MirBlockId fail_block);

static bool mir_bind_pattern(MirBuilder *builder, MirCtx *ctx, Ast *pattern,
                             MirValueId value, Type *value_type) {
  if (!ctx || !pattern) {
    return false;
  }

  if (pattern->tag == AST_LET) {
    pattern = pattern->data.AST_LET.binding;
  }

  switch (pattern->tag) {
  case AST_PLACEHOLDER_ID:
    return true;
  case AST_INT:
  case AST_UINT64:
  case AST_FLOAT:
  case AST_DOUBLE:
  case AST_STRING:
  case AST_CHAR:
  case AST_BOOL:
  case AST_VOID:
    return true;
  case AST_IDENTIFIER:
    if (ast_is_placeholder_id(pattern)) {
      return true;
    }
    return mir_bind_identifier(ctx, pattern, value);
  case AST_MATCH_GUARD_CLAUSE:
    return mir_bind_pattern(builder, ctx,
                            pattern->data.AST_MATCH_GUARD_CLAUSE.test_expr,
                            value, value_type);
  case AST_APPLICATION: {
    if (!builder || !builder->fn || value == MIR_NO_VALUE ||
        !mir_is_list_cons_pattern(pattern) || !is_list_type(value_type)) {
      return false;
    }

    // A cons binding is a single-arm match with no fallback.
    MirBlock *bound = mir_function_add_block(builder->fn, "let.cons");
    MirBlock *failed = mir_function_add_block(builder->fn, "let.no_match");
    if (!bound || !failed ||
        !mir_lower_pattern_to_cfg(builder, ctx, pattern, value, value_type,
                                  bound->id, failed->id)) {
      mir_builder_error_at(builder, pattern, "cannot lower list binding");
      return false;
    }

    mir_builder_position_at_end(builder, failed);
    mir_builder_set_unreachable(builder);
    mir_builder_position_at_end(builder, bound);
    return true;
  }
  case AST_TUPLE:
    if (!builder || value == MIR_NO_VALUE) {
      return false;
    }
    for (size_t i = 0; i < pattern->data.AST_LIST.len; i++) {
      Ast *item = pattern->data.AST_LIST.items + i;
      Type *item_type = mir_tuple_field_type(value_type, i);
      if (!item_type) {
        item_type = item->type;
      }
      MirValueId item_value = mir_tuple_get(builder, item_type, item, value, i);
      if (item_value == MIR_NO_VALUE ||
          !mir_bind_pattern(builder, ctx, item, item_value, item_type)) {
        return false;
      }
    }
    return true;
  default:
    return false;
  }
}

static const char *mir_obj_name(MirArena *arena, ObjString name,
                                const char *fallback) {
  if (name.chars && name.length > 0) {
    return mir_arena_strndup(arena, name.chars, (size_t)name.length);
  }
  return mir_arena_strdup(arena, fallback ? fallback : "<anonymous>");
}

static const char *mir_lambda_name(MirArena *arena, Ast *ast,
                                   const char *fallback) {
  if (!ast || (ast->tag != AST_LAMBDA && ast->tag != AST_MODULE)) {
    return mir_arena_strdup(arena, fallback ? fallback : "<anonymous>");
  }
  return mir_obj_name(arena, ast->data.AST_LAMBDA.fn_name, fallback);
}

static const char *mir_unique_function_name(MirProgram *program,
                                            const char *base_name) {
  if (!program || !program->arena || !base_name) {
    return NULL;
  }

  if (!mir_program_find_function_by_name(program, base_name)) {
    return mir_arena_strdup(program->arena, base_name);
  }

  return mir_arena_printf(program->arena, "%s.%zu", base_name,
                          program->functions.len);
}

MirValueId mir_function_add_value(MirFunction *fn, Type *type, Ast *origin);
static MirFunction *mir_builder_function(MirProgram *program, Ast *fn_ast,
                                         const char *name, MirCtx *ctx);
static bool mir_populate_function_body(MirProgram *program, MirFunction *fn,
                                       Ast *fn_ast, MirCtx *ctx,
                                       const char *self_name);
MirSymbol *mir_resolve_ast_symbol(MirBuilder *builder, Ast *ast, MirCtx *ctx);

/* Find the instruction that defines `value` (whose result == value), scanning
   all blocks. Used by the lowering to inspect an RC marker's operand: e.g. to
   skip a dup/drop when the operand is a constant (constants have no heap
   allocation to refcount). */
MirInstr *mir_function_find_def_instr(MirFunction *fn, MirValueId value) {
  if (!fn || value == MIR_NO_VALUE) {
    return NULL;
  }

  for (size_t i = 0; i < fn->blocks.len; i++) {
    MirBlock *block = fn->blocks.items[i];
    if (!block) {
      continue;
    }
    for (size_t j = 0; j < block->instrs.len; j++) {
      MirInstr *instr = &block->instrs.items[j];
      if (instr->result == value) {
        return instr;
      }
    }
  }

  return NULL;
}

static MirFunction *mir_program_get_function(MirProgram *program,
                                             MirFunctionId id) {
  if (!program || id == MIR_NO_FUNCTION || id >= program->functions.len) {
    return NULL;
  }
  return program->functions.items[id];
}

static MirFunction *mir_program_find_function_by_name(MirProgram *program,
                                                      const char *name) {
  if (!program || !name) {
    return NULL;
  }

  for (size_t i = 0; i < program->functions.len; i++) {
    MirFunction *fn = program->functions.items[i];
    if (fn && fn->name && CHARS_EQ(fn->name, name)) {
      return fn;
    }
  }

  return NULL;
}

static MirFunction *mir_program_find_scoped_function(MirProgram *program,
                                                     MirFunction *scope_fn,
                                                     const char *name) {
  if (!program || !program->arena || !scope_fn || !scope_fn->name || !name) {
    return NULL;
  }

  const char *scope_name = scope_fn->name;
  const char *end = scope_name + strlen(scope_name);
  while (end > scope_name) {
    const char *dot = end;
    while (dot > scope_name && dot[-1] != '.') {
      dot--;
    }
    if (dot == scope_name) {
      break;
    }

    dot--;
    size_t prefix_len = (size_t)(dot - scope_name);
    if (prefix_len == 0) {
      break;
    }

    const char *candidate = mir_arena_printf(program->arena, "%.*s.%s",
                                             (int)prefix_len, scope_name, name);
    MirFunction *fn = mir_program_find_function_by_name(program, candidate);
    if (fn) {
      return fn;
    }
    end = dot;
  }

  return NULL;
}

static MirModule *mir_program_get_module(MirProgram *program, MirModuleId id) {
  if (!program || id == MIR_NO_MODULE || id >= program->modules.len) {
    return NULL;
  }
  return program->modules.items[id];
}

static MirModule *mir_program_add_module(MirProgram *program, const char *name,
                                         Type *type, Ast *origin,
                                         MirModuleId parent) {
  if (!program || !program->arena) {
    return NULL;
  }

  MirModule *module = mir_arena_alloc(program->arena, sizeof(MirModule),
                                      MIR_ALIGNOF(MirModule));
  if (!module) {
    return NULL;
  }
  memset(module, 0, sizeof(*module));
  module->id = (MirModuleId)program->modules.len;
  module->name = name ? mir_arena_strdup(program->arena, name) : NULL;
  module->path = NULL;
  module->type = type;
  module->origin = origin;
  module->parent = parent;
  module->init = MIR_NO_FUNCTION;
  ht_init_with_allocator(&module->exports,
                         (ht_allocator){.alloc = mir_ht_alloc,
                                        .free = NULL,
                                        .ctx = program->arena});

  MIR_VEC_PUSH(program->arena, &program->modules, MirModule *, module);
  return module;
}

static bool mir_module_bind_symbol(MirProgram *program, MirModuleId module_id,
                                   const char *name, MirSymbol *symbol) {
  MirModule *module = mir_program_get_module(program, module_id);
  if (!module || !name || !symbol) {
    return false;
  }
  return ht_set(&module->exports, name, symbol) != NULL;
}

static MirSymbol *mir_module_lookup_symbol(MirProgram *program,
                                           MirModuleId module_id,
                                           const char *name,
                                           bool include_parents) {
  if (!program || module_id == MIR_NO_MODULE || !name) {
    return NULL;
  }

  for (MirModule *module = mir_program_get_module(program, module_id); module;
       module = include_parents
                    ? mir_program_get_module(program, module->parent)
                    : NULL) {
    MirSymbol *symbol = ht_get(&module->exports, name);
    if (symbol) {
      return symbol;
    }
    if (!include_parents) {
      break;
    }
  }
  return NULL;
}

MirSymbol *mir_ctx_lookup_symbol(MirProgram *program, MirCtx *ctx,
                                 const char *name) {
  if (!name) {
    return NULL;
  }

  if (ctx) {
    for (MirStackFrame *frame = ctx->frame; frame; frame = frame->next) {
      bool is_local = (frame == ctx->frame);
      if (!frame->table) {
        continue;
      }
      MirSymbol *symbol = ht_get(frame->table, name);
      if (!symbol) {
        continue;
      }
      // Skip MIR_SYMBOL_VALUE bound in a prior MirProgram: its as.value is
      // a program-relative id that's stale here. MIR_SYMBOL_FUNCTION is
      // now durable by pointer (MirFunction * survives across programs),
      // so it is NOT skipped. Name-keyed kinds (GLOBAL, MODULE, EXPR) are
      // durable and re-resolve in the current program. Falling through
      // lets the caller reach the name-based resolution paths
      // (mir_program_find_function_by_name, builtin lookup) that emit
      // fresh references here.
      if (program && symbol->kind == MIR_SYMBOL_VALUE &&
          symbol->generation != program->generation) {
        continue;
      }
      // On parent (non-local) frames, only resolve durable/name-keyed
      // symbol kinds (GLOBAL / FUNCTION / EXTERN_FUNCTION / CUSTOM). A
      // function body is chained to the parent so closures can read
      // top-level globals via global_load, call durable functions, and
      // dispatch extension-owned custom symbols, but it must NOT pick up
      // parent-frame VALUE / MODULE / EXPR entries, which are
      // program-relative and would resolve incorrectly (or with a NULL
      // type) here.
      if (!is_local && symbol->kind != MIR_SYMBOL_GLOBAL &&
          symbol->kind != MIR_SYMBOL_FUNCTION &&
          symbol->kind != MIR_SYMBOL_EXTERN_FUNCTION &&
          symbol->kind != MIR_SYMBOL_CUSTOM &&
          !(symbol->kind == MIR_SYMBOL_MODULE && symbol->module_path)) {
        continue;
      }
      return symbol;
    }

    MirSymbol *symbol =
        mir_module_lookup_symbol(program, ctx->current_module, name, true);
    if (symbol) {
      return symbol;
    }
  }

  return NULL;
}

bool mir_ctx_bind_export_custom_symbol(MirProgram *program, MirCtx *ctx,
                                       const char *name, Type *type,
                                       Ast *origin,
                                       MirCustomSymbolHandler handler,
                                       void *data) {
  if (!mir_ctx_bind_custom_symbol(ctx, name, type, origin, handler, data)) {
    return false;
  }

  if (!ctx || !ctx->export_bindings || ctx->current_module == MIR_NO_MODULE) {
    return true;
  }

  MirSymbol *symbol = mir_ctx_lookup_symbol(program, ctx, name);
  return symbol &&
         mir_module_bind_symbol(program, ctx->current_module, name, symbol);
}

static MirFunction *mir_program_find_specialization(MirProgram *program,
                                                    MirFunction *source,
                                                    Type *type, const char *name) {
  if (!program || !source || !type) {
    return NULL;
  }

  for (size_t i = 0; i < program->functions.len; i++) {
    MirFunction *fn = program->functions.items[i];
    if (fn && fn->specialization_of == source && fn->specialization_type &&
        name && strcmp(fn->name, name) == 0 &&
        types_equal(fn->specialization_type, type)) {
      return fn;
    }
  }

  return NULL;
}

MirFunction *mir_program_add_function(MirProgram *program, const char *name,
                                      Type *type, Ast *origin) {
  return mir_program_add_function_arena(program, name, type, origin,
                                        program ? program->arena : NULL);
}

MirFunction *mir_program_add_function_arena(MirProgram *program,
                                            const char *name, Type *type,
                                            Ast *origin,
                                            MirArena *alloc_arena) {
  if (!program || !program->arena) {
    return NULL;
  }

  MirArena *fn_arena = alloc_arena ? alloc_arena : program->arena;
  MirFunction *fn =
      mir_arena_alloc(fn_arena, sizeof(MirFunction), MIR_ALIGNOF(MirFunction));
  if (!fn) {
    return NULL;
  }

  memset(fn, 0, sizeof(MirFunction));
  fn->id = (MirFunctionId)program->functions.len;
  fn->arena = fn_arena;
  fn->name = mir_arena_strdup(fn_arena, name ? name : "<anonymous>");
  fn->type = type;
  fn->origin = origin;
  fn->definition_module = program->build_module;
  fn->materialization_module = program->build_module;
  fn->owner_generation = program->generation;
  fn->specialization_of = NULL;
  fn->specialization_type = NULL;
  fn->summary.result = mir_default_result_ownership(type);

  MIR_VEC_PUSH(program->arena, &program->functions, MirFunction *, fn);
  return fn;
}

MirValueId mir_function_add_param(MirFunction *fn, const char *name, Type *type,
                                  Ast *origin) {
  if (!fn || !fn->arena) {
    return MIR_NO_VALUE;
  }

  MirValueId value = mir_function_add_value(fn, type, origin);
  if (value == MIR_NO_VALUE) {
    return MIR_NO_VALUE;
  }

  MirParam param = {.value = value,
                    .name = mir_arena_strdup(fn->arena, name ? name : "_"),
                    .type = type,
                    .origin = origin};
  MIR_VEC_PUSH(fn->arena, &fn->params, MirParam, param);
  mir_operand_use_vec_push(fn->arena, &fn->summary.param_uses,
                           mir_default_param_use(param.name, type));
  return value;
}

static void mir_function_set_param_use(MirFunction *fn, size_t index,
                                       MirOperandUse use) {
  if (!fn || index >= fn->summary.param_uses.len ||
      !fn->summary.param_uses.items) {
    return;
  }
  fn->summary.param_uses.items[index] = use;
}

MirOperandUse mir_function_param_use(const MirFunction *fn, size_t index) {
  if (!fn || index >= fn->summary.param_uses.len ||
      !fn->summary.param_uses.items) {
    return MIR_OPERAND_USE_CONSUME;
  }
  return fn->summary.param_uses.items[index];
}

MirResultOwnership mir_function_result_ownership(const MirFunction *fn) {
  return fn ? fn->summary.result : MIR_RESULT_NONE;
}

static bool mir_function_add_extern_params(MirFunction *fn, Type *type,
                                           Ast *origin) {
  if (!fn || !type) {
    return false;
  }

  if (type->kind == T_FN && type->data.T_FN.from &&
      type->data.T_FN.from->kind == T_VOID) {
    return true;
  }

  size_t index = 0;
  for (Type *cursor = type; cursor && cursor->kind == T_FN;
       cursor = cursor->data.T_FN.to, index++) {
    const char *name = mir_arena_printf(fn->arena, "arg%zu", index);
    MirValueId param = mir_function_add_param(fn, name ? name : "arg",
                                              cursor->data.T_FN.from, origin);
    if (param == MIR_NO_VALUE) {
      return false;
    }
    mir_function_set_param_use(fn, index, MIR_OPERAND_USE_BORROW);
  }

  return true;
}

MirFunction *mir_program_add_extern_function_arena(MirProgram *program,
                                                   const char *name, Type *type,
                                                   Ast *origin,
                                                   MirArena *alloc_arena);

MirFunction *mir_program_add_extern_function(MirProgram *program,
                                             const char *name, Type *type,
                                             Ast *origin) {
  return mir_program_add_extern_function_arena(program, name, type, origin,
                                               NULL);
}

MirFunction *mir_program_add_extern_function_arena(MirProgram *program,
                                                   const char *name, Type *type,
                                                   Ast *origin,
                                                   MirArena *alloc_arena) {
  if (!program || !name || !type) {
    return NULL;
  }

  bool needs_durable = alloc_arena && alloc_arena == program->durable_arena;
  MirFunction *existing = mir_program_find_function_by_name(program, name);
  if (existing && existing->is_extern && existing->type &&
      types_equal(existing->type, type) &&
      (!needs_durable || existing->arena == alloc_arena)) {
    return existing;
  }

  MirFunction *fn =
      mir_program_add_function_arena(program, name, type, origin, alloc_arena);
  if (!fn) {
    return NULL;
  }
  fn->is_extern = true;
  mir_function_add_extern_params(fn, type, origin);
  return fn;
}

bool mir_program_add_llvm_bitcode(MirProgram *program, const char *path) {
  if (!program || !program->arena || !path || path[0] == '\0') {
    return false;
  }

  for (size_t i = 0; i < program->llvm_bitcode_paths.len; i++) {
    const char *existing = program->llvm_bitcode_paths.items
                               ? program->llvm_bitcode_paths.items[i]
                               : NULL;
    if (existing && strcmp(existing, path) == 0) {
      return true;
    }
  }

  const char *copy = mir_arena_strdup(program->arena, path);
  if (!copy) {
    return false;
  }

  size_t old_len = program->llvm_bitcode_paths.len;
  mir_string_vec_push(program->arena, &program->llvm_bitcode_paths, copy);
  return program->llvm_bitcode_paths.len == old_len + 1;
}

MirBlock *mir_function_add_block(MirFunction *fn, const char *name) {
  if (!fn || !fn->arena) {
    return NULL;
  }

  MirBlock *block =
      mir_arena_alloc(fn->arena, sizeof(MirBlock), MIR_ALIGNOF(MirBlock));

  if (!block) {
    return NULL;
  }

  memset(block, 0, sizeof(MirBlock));
  block->id = (MirBlockId)fn->blocks.len;
  block->name = mir_arena_strdup(fn->arena, name ? name : "bb");
  block->term = (MirTerminator){.kind = MIR_TERM_NONE,
                                .value = MIR_NO_VALUE,
                                .cond = MIR_NO_VALUE,
                                .target = MIR_NO_BLOCK,
                                .then_block = MIR_NO_BLOCK,
                                .else_block = MIR_NO_BLOCK};

  MIR_VEC_PUSH(fn->arena, &fn->blocks, MirBlock *, block);
  return block;
}

void mir_builder_init(MirBuilder *builder, MirProgram *program,
                      MirFunction *fn) {
  if (!builder) {
    return;
  }

  builder->program = program;
  builder->fn = fn;
  builder->block = NULL;
}

void mir_builder_position_at_end(MirBuilder *builder, MirBlock *block) {
  if (!builder) {
    return;
  }
  builder->block = block;
}

void mir_builder_set_return(MirBuilder *builder, MirValueId value) {
  if (!builder || !builder->block) {
    return;
  }
  builder->block->term = (MirTerminator){.kind = MIR_TERM_RETURN,
                                         .value = value,
                                         .cond = MIR_NO_VALUE,
                                         .target = MIR_NO_BLOCK,
                                         .then_block = MIR_NO_BLOCK,
                                         .else_block = MIR_NO_BLOCK};
}

void mir_builder_set_br(MirBuilder *builder, MirBlockId target) {
  if (!builder || !builder->block) {
    return;
  }
  builder->block->term = (MirTerminator){.kind = MIR_TERM_BR,
                                         .value = MIR_NO_VALUE,
                                         .cond = MIR_NO_VALUE,
                                         .target = target,
                                         .then_block = MIR_NO_BLOCK,
                                         .else_block = MIR_NO_BLOCK};
}

void mir_builder_set_cond(MirBuilder *builder, MirValueId cond,
                          MirBlockId then_block, MirBlockId else_block) {
  if (!builder || !builder->block) {
    return;
  }
  builder->block->term = (MirTerminator){.kind = MIR_TERM_COND,
                                         .value = MIR_NO_VALUE,
                                         .cond = cond,
                                         .target = MIR_NO_BLOCK,
                                         .then_block = then_block,
                                         .else_block = else_block};
}

static void mir_builder_set_tail_call(MirBuilder *builder, MirValueId callee,
                                      MirValueIdVec args) {
  if (!builder || !builder->block) {
    return;
  }
  builder->block->term = (MirTerminator){.kind = MIR_TERM_TAIL_CALL,
                                         .value = callee,
                                         .cond = MIR_NO_VALUE,
                                         .target = MIR_NO_BLOCK,
                                         .then_block = MIR_NO_BLOCK,
                                         .else_block = MIR_NO_BLOCK,
                                         .args = args};
}

void mir_builder_set_unreachable(MirBuilder *builder) {
  if (!builder || !builder->block) {
    return;
  }
  builder->block->term = (MirTerminator){.kind = MIR_TERM_UNREACHABLE,
                                         .value = MIR_NO_VALUE,
                                         .cond = MIR_NO_VALUE,
                                         .target = MIR_NO_BLOCK,
                                         .then_block = MIR_NO_BLOCK,
                                         .else_block = MIR_NO_BLOCK};
}

static void mir_builder_set_unreachable_if_open(MirBuilder *builder) {
  if (!builder || !builder->block ||
      builder->block->term.kind != MIR_TERM_NONE) {
    return;
  }
  mir_builder_set_unreachable(builder);
}

MirInstr mir_make_instr(MirInstrKind kind, Type *type, Ast *origin) {
  return (MirInstr){
      .kind = kind,
      .result = MIR_NO_VALUE,
      .type = type,
      .origin = origin,
  };
}

// Private emission helpers. Each one builds a single MIR_OP/MIR_EXTRACT/
// MIR_CONSTRUCT/MIR_CONST/MIR_CALL-like instruction from its operands and
// appends it to the builder's current block, returning the new value id. The
// public mir_* wrappers below keep their existing signatures and just forward
// to these so the per-opcode bodies stay one or two lines.
//
// Construct helpers initialize `reuse_token = MIR_NO_VALUE` (no reuse by
// default); the Perceus pairing pass later sets it to a drop-reuse token for
// reuse-aware cons. MIR_NO_VALUE is -1, but `mir_make_instr` zero-fills, so
// the explicit init is required to avoid a spurious token value of 0.

MirValueId mir_emit_const(MirBuilder *builder, MirConst const_value, Type *type,
                          Ast *origin) {
  MirInstr instr = mir_make_instr(MIR_CONST, type, origin);
  instr.data.const_value = const_value;
  return mir_builder_append_instr(builder, instr);
}

MirValueId mir_emit_op0(MirBuilder *builder, MirOpKind kind, Type *type,
                        Ast *origin) {
  MirInstr instr = mir_make_instr(MIR_OP, type, origin);
  instr.data.op.kind = kind;
  instr.data.op.argc = 0;
  return mir_builder_append_instr(builder, instr);
}

MirValueId mir_emit_op1(MirBuilder *builder, MirOpKind kind, Type *type,
                        Ast *origin, MirValueId a) {
  if (a == MIR_NO_VALUE) {
    return MIR_NO_VALUE;
  }
  MirInstr instr = mir_make_instr(MIR_OP, type, origin);
  instr.data.op.kind = kind;
  instr.data.op.argc = 1;
  instr.data.op.operands[0] = a;
  return mir_builder_append_instr(builder, instr);
}

MirValueId mir_emit_op2(MirBuilder *builder, MirOpKind kind, Type *type,
                        Ast *origin, MirValueId a, MirValueId b) {
  if (a == MIR_NO_VALUE || b == MIR_NO_VALUE) {
    return MIR_NO_VALUE;
  }
  MirInstr instr = mir_make_instr(MIR_OP, type, origin);
  instr.data.op.kind = kind;
  instr.data.op.argc = 2;
  instr.data.op.operands[0] = a;
  instr.data.op.operands[1] = b;
  return mir_builder_append_instr(builder, instr);
}

MirValueId mir_emit_op3(MirBuilder *builder, MirOpKind kind, Type *type,
                        Ast *origin, MirValueId a, MirValueId b, MirValueId c) {
  if (a == MIR_NO_VALUE || b == MIR_NO_VALUE || c == MIR_NO_VALUE) {
    return MIR_NO_VALUE;
  }
  MirInstr instr = mir_make_instr(MIR_OP, type, origin);
  instr.data.op.kind = kind;
  instr.data.op.argc = 3;
  instr.data.op.operands[0] = a;
  instr.data.op.operands[1] = b;
  instr.data.op.operands[2] = c;
  return mir_builder_append_instr(builder, instr);
}

MirValueId mir_emit_extract(MirBuilder *builder, MirExtractKind kind,
                            Type *type, Ast *origin, MirValueId value) {
  if (value == MIR_NO_VALUE) {
    return MIR_NO_VALUE;
  }
  MirInstr instr = mir_make_instr(MIR_EXTRACT, type, origin);
  instr.data.extract.kind = kind;
  instr.data.extract.value = value;
  return mir_builder_append_instr(builder, instr);
}

MirValueId mir_emit_extract_field(MirBuilder *builder, Type *type, Ast *origin,
                                  MirValueId value, size_t index,
                                  const char *name) {
  if (value == MIR_NO_VALUE) {
    return MIR_NO_VALUE;
  }
  MirInstr instr = mir_make_instr(MIR_EXTRACT, type, origin);
  instr.data.extract.kind = MIR_EXTRACT_FIELD;
  instr.data.extract.value = value;
  instr.data.extract.index = index;
  instr.data.extract.name = name;
  return mir_builder_append_instr(builder, instr);
}

MirValueId mir_emit_construct(MirBuilder *builder, MirConstructKind kind,
                              Type *type, Ast *origin) {
  MirInstr instr = mir_make_instr(MIR_CONSTRUCT, type, origin);
  instr.data.construct.kind = kind;
  instr.data.construct.reuse_token = MIR_NO_VALUE;
  return mir_builder_append_instr(builder, instr);
}

MirValueId mir_emit_construct_items(MirBuilder *builder, MirConstructKind kind,
                                    Type *type, Ast *origin,
                                    MirValueIdVec items) {
  MirInstr instr = mir_make_instr(MIR_CONSTRUCT, type, origin);
  instr.data.construct.kind = kind;
  instr.data.construct.items = items;
  instr.data.construct.reuse_token = MIR_NO_VALUE;
  return mir_builder_append_instr(builder, instr);
}

MirValueId mir_emit_construct_ops2(MirBuilder *builder, MirConstructKind kind,
                                   Type *type, Ast *origin, MirValueId a,
                                   MirValueId b) {
  if (a == MIR_NO_VALUE || b == MIR_NO_VALUE) {
    return MIR_NO_VALUE;
  }
  MirInstr instr = mir_make_instr(MIR_CONSTRUCT, type, origin);
  instr.data.construct.kind = kind;
  instr.data.construct.operands[0] = a;
  instr.data.construct.operands[1] = b;
  instr.data.construct.reuse_token = MIR_NO_VALUE;
  return mir_builder_append_instr(builder, instr);
}

static const char *mir_call_builtin_name(MirBuiltinSymbol *builtin, Ast *origin) {
  if (builtin) {
    return builtin->name;
  }
  if (!origin || origin->tag != AST_BINOP) {
    return NULL;
  }

  // Capture legacy operator semantics while the AST is still available.
  switch (origin->data.AST_BINOP.op) {
  case TOKEN_PLUS:
    return TYPE_NAME_OP_ADD;
  case TOKEN_MINUS:
    return TYPE_NAME_OP_SUB;
  case TOKEN_STAR:
    return TYPE_NAME_OP_MUL;
  case TOKEN_SLASH:
    return TYPE_NAME_OP_DIV;
  default:
    return NULL;
  }
}

// Initialize the common call-shaped payload shared by MIR_CALL, MIR_CORO_NEW,
// MIR_CORO_NEXT and MIR_CORO_RESET. The caller still owns specialization of
// the instr (callee_type, builtin, etc.) before appending.
void mir_emit_call_init(MirInstr *instr, MirValueId callee,
                        MirBuiltinSymbol *builtin, Type *callee_type) {
  instr->data.call.callee = callee;
  instr->data.call.builtin = builtin;
  instr->data.call.builtin_name = mir_call_builtin_name(builtin, instr->origin);
  instr->data.call.callee_type = callee_type;
  instr->data.call.specialized_fn = NULL;
}

MirValueId mir_function_add_value(MirFunction *fn, Type *type, Ast *origin) {
  if (!fn || !fn->arena) {
    return MIR_NO_VALUE;
  }

  MirValue value = {
      .id = (MirValueId)fn->values.len,
      .type = type,
      .origin = origin,
      .ea_md = NULL,
      .callable_summary = mir_callable_summary_from_type(fn->arena, type),
  };
  MIR_VEC_PUSH(fn->arena, &fn->values, MirValue, value);
  return value.id;
}

MirValueId mir_append_instr(MirFunction *fn, MirBlock *block, MirInstr instr) {
  if (!fn || !block) {
    return MIR_NO_VALUE;
  }

  instr.result = mir_function_add_value(fn, instr.type, instr.origin);
  MIR_VEC_PUSH(fn->arena, &block->instrs, MirInstr, instr);
  return instr.result;
}

static void mir_attach_value_callable_summary(MirBuilder *builder,
                                              MirInstr *instr,
                                              MirValueId result) {
  if (!builder || !builder->program || !builder->fn || !instr ||
      result == MIR_NO_VALUE) {
    return;
  }

  switch (instr->kind) {
  case MIR_FN_REF: {
    MirFunction *target = instr->data.fn_ref.fn;
    if (target) {
      mir_function_set_value_callable_summary(builder->fn, result,
                                              &target->summary);
    }
    break;
  }
  case MIR_CONSTRUCT: {
    if (instr->data.construct.kind != MIR_CONSTRUCT_CLOSURE) {
      break;
    }
    MirFunction *impl = mir_program_get_function(builder->program,
                                                 instr->data.construct.impl_fn);
    if (impl) {
      mir_function_set_value_callable_summary(builder->fn, result,
                                              &impl->summary);
    }
    break;
  }
  case MIR_EXTRACT: {
    if (instr->data.extract.kind != MIR_EXTRACT_CLOSURE_FN) {
      break;
    }
    const MirFnSummary *summary =
        mir_value_callable_summary(builder->fn, instr->data.extract.value);
    mir_function_set_value_callable_summary(builder->fn, result, summary);
    break;
  }
  default:
    break;
  }
}

MirValueId mir_builder_append_instr(MirBuilder *builder, MirInstr instr) {
  if (!builder || !builder->fn || !builder->block ||
      builder->block->term.kind != MIR_TERM_NONE) {
    return MIR_NO_VALUE;
  }
  MirValueId result = mir_append_instr(builder->fn, builder->block, instr);
  mir_attach_value_callable_summary(builder, &instr, result);
  return result;
}

static MirOperand mir_make_operand(MirValueId value, MirOperandRole role,
                                   MirOperandUse use, size_t index) {
  return (MirOperand){
      .value = value,
      .role = role,
      .use = use,
      .index = index,
  };
}

static bool mir_instr_is_call_like(const MirInstr *instr) {
  return instr && (instr->kind == MIR_CALL || instr->kind == MIR_CORO_NEW ||
                   instr->kind == MIR_CORO_NEXT);
}

static MirOperandUse mir_call_operand_use(const MirInstr *instr, size_t index) {
  if (!mir_instr_is_call_like(instr) ||
      index >= instr->data.call.operand_uses.len ||
      !instr->data.call.operand_uses.items) {
    return MIR_OPERAND_USE_CONSUME;
  }
  return instr->data.call.operand_uses.items[index];
}

static MirOperandRole mir_op_operand_role(const MirInstr *instr, size_t index) {
  if (!instr || instr->kind != MIR_OP) {
    return MIR_OPERAND_ROLE_VALUE;
  }

  switch (instr->data.op.kind) {
  case MIR_OP_KIND_TAG_EQ:
    return MIR_OPERAND_ROLE_TAG;
  case MIR_OP_KIND_LIST_IS_EMPTY:
  case MIR_OP_KIND_LIST_REVERSE:
  case MIR_OP_KIND_ARRAY_SIZE:
    return MIR_OPERAND_ROLE_CONTAINER;
  case MIR_OP_KIND_ARRAY_SET:
    if (index == 0) {
      return MIR_OPERAND_ROLE_CONTAINER;
    }
    if (index == 1) {
      return MIR_OPERAND_ROLE_INDEX;
    }
    return MIR_OPERAND_ROLE_ELEMENT;
  case MIR_OP_KIND_PTR_OFFSET:
    return index == 1 ? MIR_OPERAND_ROLE_INDEX : MIR_OPERAND_ROLE_VALUE;
  case MIR_OP_KIND_LOAD:
  case MIR_OP_KIND_LOAD_OWNED:
    return MIR_OPERAND_ROLE_VALUE;
  case MIR_OP_KIND_STORE:
    return index == 1 ? MIR_OPERAND_ROLE_ELEMENT : MIR_OPERAND_ROLE_VALUE;
  case MIR_OP_KIND_GLOBAL_STORE:
    return MIR_OPERAND_ROLE_VALUE;
  default:
    return MIR_OPERAND_ROLE_VALUE;
  }
}

static MirOperandUse mir_op_operand_use(const MirInstr *instr, size_t index) {
  if (!instr || instr->kind != MIR_OP) {
    return MIR_OPERAND_USE_BORROW;
  }

  return (instr->data.op.kind == MIR_OP_KIND_DYNAMIC ||
          instr->data.op.kind == MIR_OP_KIND_DYNAMIC_REBOX ||
          (instr->data.op.kind == MIR_OP_KIND_DYNAMIC_SET && index == 1) ||
          (instr->data.op.kind == MIR_OP_KIND_LIST_REVERSE && index == 0) ||
          (instr->data.op.kind == MIR_OP_KIND_ARRAY_SET && index == 2) ||
          (instr->data.op.kind == MIR_OP_KIND_STORE && index == 1) ||
          (instr->data.op.kind == MIR_OP_KIND_GLOBAL_STORE && index == 0))
             ? MIR_OPERAND_USE_CONSUME
             : MIR_OPERAND_USE_BORROW;
}

static bool mir_visit_operand(MirInstr *instr, MirOperandVisitor visitor,
                              MirOperand operand, void *ctx) {
  return !visitor || visitor(instr, operand, ctx);
}

static bool mir_extract_for_each_operand(MirInstr *instr,
                                         MirOperandVisitor visitor, void *ctx) {
  if (!instr || instr->kind != MIR_EXTRACT) {
    return false;
  }

  switch (instr->data.extract.kind) {
  case MIR_EXTRACT_ARRAY_AT:
    return mir_visit_operand(instr, visitor,
                             mir_make_operand(instr->data.extract.value,
                                              MIR_OPERAND_ROLE_CONTAINER,
                                              MIR_OPERAND_USE_BORROW, 0),
                             ctx) &&
           mir_visit_operand(instr, visitor,
                             mir_make_operand(instr->data.extract.index_value,
                                              MIR_OPERAND_ROLE_INDEX,
                                              MIR_OPERAND_USE_BORROW, 1),
                             ctx);
  case MIR_EXTRACT_ARRAY_OFFSET:
    return mir_visit_operand(instr, visitor,
                             mir_make_operand(instr->data.extract.index_value,
                                              MIR_OPERAND_ROLE_INDEX,
                                              MIR_OPERAND_USE_BORROW, 0),
                             ctx) &&
           mir_visit_operand(instr, visitor,
                             mir_make_operand(instr->data.extract.value,
                                              MIR_OPERAND_ROLE_CONTAINER,
                                              MIR_OPERAND_USE_BORROW, 1),
                             ctx);
  case MIR_EXTRACT_VARIANT_TAG:
  case MIR_EXTRACT_CLOSURE_FN:
  case MIR_EXTRACT_CLOSURE_ENV:
    return mir_visit_operand(instr, visitor,
                             mir_make_operand(instr->data.extract.value,
                                              MIR_OPERAND_ROLE_VALUE,
                                              MIR_OPERAND_USE_BORROW, 0),
                             ctx);
  case MIR_EXTRACT_FIELD:
  case MIR_EXTRACT_VARIANT_PAYLOAD:
  case MIR_EXTRACT_LIST_HEAD:
  case MIR_EXTRACT_LIST_TAIL:
  case MIR_EXTRACT_ARRAY_SUCC:
    return mir_visit_operand(instr, visitor,
                             mir_make_operand(instr->data.extract.value,
                                              MIR_OPERAND_ROLE_CONTAINER,
                                              MIR_OPERAND_USE_BORROW, 0),
                             ctx);
  }

  return true;
}

static MirOperandUse mir_construct_item_use(const MirInstr *instr) {
  return instr && instr->kind == MIR_CONSTRUCT &&
                 instr->data.construct.kind == MIR_CONSTRUCT_TUPLE &&
                 instr->type && is_array_type(instr->type)
             ? MIR_OPERAND_USE_BORROW
             : MIR_OPERAND_USE_CONSUME;
}

/* Enumerate the operands of a construct instruction for a visitor (used by
   liveness counting, escape propagation, and operand rewriting). For a
   reuse-aware list cons the drop-reuse token is also visited as a borrowed
   value so liveness keeps the dropped value live up to the cons. */
static bool mir_construct_for_each_operand(MirInstr *instr,
                                           MirOperandVisitor visitor,
                                           void *ctx) {
  if (!instr || instr->kind != MIR_CONSTRUCT) {
    return false;
  }

  switch (instr->data.construct.kind) {
  case MIR_CONSTRUCT_TUPLE:
  case MIR_CONSTRUCT_VARIANT:
  case MIR_CONSTRUCT_CLOSURE_ENV:
    for (size_t i = 0; i < instr->data.construct.items.len; i++) {
      if (!mir_visit_operand(
              instr, visitor,
              mir_make_operand(instr->data.construct.items.items[i],
                               MIR_OPERAND_ROLE_FIELD,
                               mir_construct_item_use(instr), i),
              ctx)) {
        return false;
      }
    }
    return true;
  case MIR_CONSTRUCT_ARRAY_LITERAL:
    for (size_t i = 0; i < instr->data.construct.items.len; i++) {
      if (!mir_visit_operand(
              instr, visitor,
              mir_make_operand(instr->data.construct.items.items[i],
                               MIR_OPERAND_ROLE_ELEMENT,
                               MIR_OPERAND_USE_CONSUME, i),
              ctx)) {
        return false;
      }
    }
    return true;
  case MIR_CONSTRUCT_LIST_CONS: {
    bool ok =
        mir_visit_operand(instr, visitor,
                          mir_make_operand(instr->data.construct.operands[0],
                                           MIR_OPERAND_ROLE_ELEMENT,
                                           MIR_OPERAND_USE_CONSUME, 0),
                          ctx) &&
        mir_visit_operand(instr, visitor,
                          mir_make_operand(instr->data.construct.operands[1],
                                           MIR_OPERAND_ROLE_CONTAINER,
                                           MIR_OPERAND_USE_CONSUME, 1),
                          ctx);
    if (ok && instr->data.construct.reuse_token != MIR_NO_VALUE) {
      ok = mir_visit_operand(instr, visitor,
                             mir_make_operand(instr->data.construct.reuse_token,
                                              MIR_OPERAND_ROLE_VALUE,
                                              MIR_OPERAND_USE_BORROW, 2),
                             ctx);
    }
    return ok;
  }
  case MIR_CONSTRUCT_ARRAY_FILL_CONST:
    return mir_visit_operand(instr, visitor,
                             mir_make_operand(instr->data.construct.operands[0],
                                              MIR_OPERAND_ROLE_VALUE,
                                              MIR_OPERAND_USE_BORROW, 0),
                             ctx) &&
           mir_visit_operand(instr, visitor,
                             mir_make_operand(instr->data.construct.operands[1],
                                              MIR_OPERAND_ROLE_ELEMENT,
                                              MIR_OPERAND_USE_CONSUME, 1),
                             ctx);
  case MIR_CONSTRUCT_ARRAY_FILL_ZEROES:
    return mir_visit_operand(instr, visitor,
                             mir_make_operand(instr->data.construct.operands[0],
                                              MIR_OPERAND_ROLE_VALUE,
                                              MIR_OPERAND_USE_BORROW, 0),
                             ctx);
  case MIR_CONSTRUCT_ARRAY_FILL:
    return mir_visit_operand(instr, visitor,
                             mir_make_operand(instr->data.construct.operands[0],
                                              MIR_OPERAND_ROLE_VALUE,
                                              MIR_OPERAND_USE_BORROW, 0),
                             ctx) &&
           mir_visit_operand(instr, visitor,
                             mir_make_operand(instr->data.construct.operands[1],
                                              MIR_OPERAND_ROLE_FUNCTION,
                                              MIR_OPERAND_USE_BORROW, 1),
                             ctx);
  case MIR_CONSTRUCT_ARRAY_RANGE:
    return mir_visit_operand(instr, visitor,
                             mir_make_operand(instr->data.construct.operands[0],
                                              MIR_OPERAND_ROLE_INDEX,
                                              MIR_OPERAND_USE_BORROW, 0),
                             ctx) &&
           mir_visit_operand(instr, visitor,
                             mir_make_operand(instr->data.construct.operands[1],
                                              MIR_OPERAND_ROLE_VALUE,
                                              MIR_OPERAND_USE_BORROW, 1),
                             ctx) &&
           mir_visit_operand(instr, visitor,
                             mir_make_operand(instr->data.construct.operands[2],
                                              MIR_OPERAND_ROLE_CONTAINER,
                                              MIR_OPERAND_USE_BORROW, 2),
                             ctx);
  case MIR_CONSTRUCT_CLOSURE:
    return mir_visit_operand(instr, visitor,
                             mir_make_operand(instr->data.construct.operands[0],
                                              MIR_OPERAND_ROLE_FUNCTION,
                                              MIR_OPERAND_USE_BORROW, 0),
                             ctx) &&
           mir_visit_operand(instr, visitor,
                             mir_make_operand(instr->data.construct.operands[1],
                                              MIR_OPERAND_ROLE_ENV,
                                              MIR_OPERAND_USE_CONSUME, 1),
                             ctx);
  case MIR_CONSTRUCT_LIST_EMPTY:
    return true;
  }

  return true;
}

bool mir_instr_for_each_operand(MirInstr *instr, MirOperandVisitor visitor,
                                void *ctx) {
  if (!instr) {
    return false;
  }

  switch (instr->kind) {
  case MIR_OP:
    for (size_t i = 0; i < instr->data.op.argc; i++) {
      if (!mir_visit_operand(instr, visitor,
                             mir_make_operand(instr->data.op.operands[i],
                                              mir_op_operand_role(instr, i),
                                              mir_op_operand_use(instr, i), i),
                             ctx)) {
        return false;
      }
    }
    return true;
  case MIR_PHI:
    for (size_t i = 0; i < instr->data.phi.incoming.len; i++) {
      if (!mir_visit_operand(
              instr, visitor,
              mir_make_operand(instr->data.phi.incoming.items[i].value,
                               MIR_OPERAND_ROLE_VALUE, MIR_OPERAND_USE_BORROW,
                               i),
              ctx)) {
        return false;
      }
    }
    return true;
  case MIR_CONSTRUCT:
    return mir_construct_for_each_operand(instr, visitor, ctx);
  case MIR_EXTRACT:
    return mir_extract_for_each_operand(instr, visitor, ctx);
  case MIR_CALL:
  case MIR_CORO_NEW:
  case MIR_CORO_NEXT:
    if (!mir_visit_operand(instr, visitor,
                           mir_make_operand(instr->data.call.callee,
                                            MIR_OPERAND_ROLE_CALLEE,
                                            MIR_OPERAND_USE_BORROW, 0),
                           ctx)) {
      return false;
    }
    for (size_t i = 0; i < instr->data.call.operands.len; i++) {
      if (!mir_visit_operand(
              instr, visitor,
              mir_make_operand(instr->data.call.operands.items[i],
                               MIR_OPERAND_ROLE_VALUE,
                               mir_call_operand_use(instr, i), i),
              ctx)) {
        return false;
      }
    }
    return true;
  case MIR_CORO_RESET:
    return mir_visit_operand(instr, visitor,
                             mir_make_operand(instr->data.call.callee,
                                              MIR_OPERAND_ROLE_VALUE,
                                              MIR_OPERAND_USE_CONSUME, 0),
                             ctx);
  default:
    return true;
  }
}

bool mir_term_for_each_operand(MirTerminator *term, MirOperandVisitor visitor,
                               void *ctx) {
  if (!term) {
    return false;
  }

  switch (term->kind) {
  case MIR_TERM_RETURN:
    return mir_visit_operand(NULL, visitor,
                             mir_make_operand(term->value,
                                              MIR_OPERAND_ROLE_RETURN,
                                              MIR_OPERAND_USE_CONSUME, 0),
                             ctx);
  case MIR_TERM_COND:
    return mir_visit_operand(NULL, visitor,
                             mir_make_operand(term->cond,
                                              MIR_OPERAND_ROLE_CONDITION,
                                              MIR_OPERAND_USE_BORROW, 0),
                             ctx);
  case MIR_TERM_YIELD:
    // Transfer ownership to the caller before suspending the coroutine.
    return mir_visit_operand(NULL, visitor,
                             mir_make_operand(term->value,
                                              MIR_OPERAND_ROLE_VALUE,
                                              MIR_OPERAND_USE_CONSUME, 0),
                             ctx);
  case MIR_TERM_CORO_RESTART:
    for (size_t i = 0; i < term->args.len; i++) {
      if (!mir_visit_operand(NULL, visitor,
                             mir_make_operand(term->args.items[i],
                                              MIR_OPERAND_ROLE_VALUE,
                                              MIR_OPERAND_USE_CONSUME, i),
                             ctx)) {
        return false;
      }
    }
    return true;
  case MIR_TERM_TAIL_CALL:
    if (!mir_visit_operand(NULL, visitor,
                           mir_make_operand(term->value,
                                            MIR_OPERAND_ROLE_CALLEE,
                                            MIR_OPERAND_USE_BORROW, 0),
                           ctx)) {
      return false;
    }
    for (size_t i = 0; i < term->args.len; i++) {
      if (!mir_visit_operand(NULL, visitor,
                             mir_make_operand(term->args.items[i],
                                              MIR_OPERAND_ROLE_VALUE,
                                              MIR_OPERAND_USE_CONSUME, i),
                             ctx)) {
        return false;
      }
    }
    return true;
  default:
    return true;
  }
}

static MirValueId mir_rewrite_operand(MirInstr *instr,
                                      MirOperandRewriter rewriter,
                                      MirOperand operand, void *ctx) {
  return rewriter ? rewriter(instr, operand, ctx) : operand.value;
}

static void mir_rewrite_extract_operands(MirInstr *instr,
                                         MirOperandRewriter rewriter,
                                         void *ctx) {
  if (!instr || instr->kind != MIR_EXTRACT) {
    return;
  }

  switch (instr->data.extract.kind) {
  case MIR_EXTRACT_ARRAY_AT:
    instr->data.extract.value = mir_rewrite_operand(
        instr, rewriter,
        mir_make_operand(instr->data.extract.value, MIR_OPERAND_ROLE_CONTAINER,
                         MIR_OPERAND_USE_BORROW, 0),
        ctx);
    instr->data.extract.index_value = mir_rewrite_operand(
        instr, rewriter,
        mir_make_operand(instr->data.extract.index_value,
                         MIR_OPERAND_ROLE_INDEX, MIR_OPERAND_USE_BORROW, 1),
        ctx);
    break;
  case MIR_EXTRACT_ARRAY_OFFSET:
    instr->data.extract.index_value = mir_rewrite_operand(
        instr, rewriter,
        mir_make_operand(instr->data.extract.index_value,
                         MIR_OPERAND_ROLE_INDEX, MIR_OPERAND_USE_BORROW, 0),
        ctx);
    instr->data.extract.value = mir_rewrite_operand(
        instr, rewriter,
        mir_make_operand(instr->data.extract.value, MIR_OPERAND_ROLE_CONTAINER,
                         MIR_OPERAND_USE_BORROW, 1),
        ctx);
    break;
  case MIR_EXTRACT_VARIANT_TAG:
  case MIR_EXTRACT_CLOSURE_FN:
  case MIR_EXTRACT_CLOSURE_ENV:
    instr->data.extract.value = mir_rewrite_operand(
        instr, rewriter,
        mir_make_operand(instr->data.extract.value, MIR_OPERAND_ROLE_VALUE,
                         MIR_OPERAND_USE_BORROW, 0),
        ctx);
    break;
  case MIR_EXTRACT_FIELD:
  case MIR_EXTRACT_VARIANT_PAYLOAD:
  case MIR_EXTRACT_LIST_HEAD:
  case MIR_EXTRACT_LIST_TAIL:
  case MIR_EXTRACT_ARRAY_SUCC:
    instr->data.extract.value = mir_rewrite_operand(
        instr, rewriter,
        mir_make_operand(instr->data.extract.value, MIR_OPERAND_ROLE_CONTAINER,
                         MIR_OPERAND_USE_BORROW, 0),
        ctx);
    break;
  }
}

/* Remap the value ids of a construct's operands through a rewriter (used
   during specialization to rewrite operands to the specialized function's
   value ids). The reuse token of a list cons is also remapped so it survives
   specialization. */
static void mir_rewrite_construct_operands(MirInstr *instr,
                                           MirOperandRewriter rewriter,
                                           void *ctx) {
  if (!instr || instr->kind != MIR_CONSTRUCT) {
    return;
  }

  switch (instr->data.construct.kind) {
  case MIR_CONSTRUCT_TUPLE:
  case MIR_CONSTRUCT_VARIANT:
  case MIR_CONSTRUCT_CLOSURE_ENV:
    for (size_t i = 0; i < instr->data.construct.items.len; i++) {
      instr->data.construct.items.items[i] = mir_rewrite_operand(
          instr, rewriter,
          mir_make_operand(instr->data.construct.items.items[i],
                           MIR_OPERAND_ROLE_FIELD,
                           mir_construct_item_use(instr), i),
          ctx);
    }
    break;
  case MIR_CONSTRUCT_ARRAY_LITERAL:
    for (size_t i = 0; i < instr->data.construct.items.len; i++) {
      instr->data.construct.items.items[i] = mir_rewrite_operand(
          instr, rewriter,
          mir_make_operand(instr->data.construct.items.items[i],
                           MIR_OPERAND_ROLE_ELEMENT, MIR_OPERAND_USE_CONSUME,
                           i),
          ctx);
    }
    break;
  case MIR_CONSTRUCT_LIST_CONS:
    instr->data.construct.operands[0] = mir_rewrite_operand(
        instr, rewriter,
        mir_make_operand(instr->data.construct.operands[0],
                         MIR_OPERAND_ROLE_ELEMENT, MIR_OPERAND_USE_CONSUME, 0),
        ctx);
    instr->data.construct.operands[1] =
        mir_rewrite_operand(instr, rewriter,
                            mir_make_operand(instr->data.construct.operands[1],
                                             MIR_OPERAND_ROLE_CONTAINER,
                                             MIR_OPERAND_USE_CONSUME, 1),
                            ctx);
    if (instr->data.construct.reuse_token != MIR_NO_VALUE) {
      instr->data.construct.reuse_token = mir_rewrite_operand(
          instr, rewriter,
          mir_make_operand(instr->data.construct.reuse_token,
                           MIR_OPERAND_ROLE_VALUE, MIR_OPERAND_USE_BORROW, 2),
          ctx);
    }
    break;
  case MIR_CONSTRUCT_ARRAY_FILL_CONST:
    instr->data.construct.operands[0] = mir_rewrite_operand(
        instr, rewriter,
        mir_make_operand(instr->data.construct.operands[0],
                         MIR_OPERAND_ROLE_VALUE, MIR_OPERAND_USE_BORROW, 0),
        ctx);
    instr->data.construct.operands[1] = mir_rewrite_operand(
        instr, rewriter,
        mir_make_operand(instr->data.construct.operands[1],
                         MIR_OPERAND_ROLE_ELEMENT, MIR_OPERAND_USE_CONSUME, 1),
        ctx);
    break;
  case MIR_CONSTRUCT_ARRAY_FILL_ZEROES:
    instr->data.construct.operands[0] = mir_rewrite_operand(
        instr, rewriter,
        mir_make_operand(instr->data.construct.operands[0],
                         MIR_OPERAND_ROLE_VALUE, MIR_OPERAND_USE_BORROW, 0),
        ctx);
    break;
  case MIR_CONSTRUCT_ARRAY_FILL:
    instr->data.construct.operands[0] = mir_rewrite_operand(
        instr, rewriter,
        mir_make_operand(instr->data.construct.operands[0],
                         MIR_OPERAND_ROLE_VALUE, MIR_OPERAND_USE_BORROW, 0),
        ctx);
    instr->data.construct.operands[1] = mir_rewrite_operand(
        instr, rewriter,
        mir_make_operand(instr->data.construct.operands[1],
                         MIR_OPERAND_ROLE_FUNCTION, MIR_OPERAND_USE_BORROW, 1),
        ctx);
    break;
  case MIR_CONSTRUCT_ARRAY_RANGE:
    instr->data.construct.operands[0] = mir_rewrite_operand(
        instr, rewriter,
        mir_make_operand(instr->data.construct.operands[0],
                         MIR_OPERAND_ROLE_INDEX, MIR_OPERAND_USE_BORROW, 0),
        ctx);
    instr->data.construct.operands[1] = mir_rewrite_operand(
        instr, rewriter,
        mir_make_operand(instr->data.construct.operands[1],
                         MIR_OPERAND_ROLE_VALUE, MIR_OPERAND_USE_BORROW, 1),
        ctx);
    instr->data.construct.operands[2] = mir_rewrite_operand(
        instr, rewriter,
        mir_make_operand(instr->data.construct.operands[2],
                         MIR_OPERAND_ROLE_CONTAINER, MIR_OPERAND_USE_BORROW, 2),
        ctx);
    break;
  case MIR_CONSTRUCT_CLOSURE:
    instr->data.construct.operands[0] = mir_rewrite_operand(
        instr, rewriter,
        mir_make_operand(instr->data.construct.operands[0],
                         MIR_OPERAND_ROLE_FUNCTION, MIR_OPERAND_USE_BORROW, 0),
        ctx);
    instr->data.construct.operands[1] = mir_rewrite_operand(
        instr, rewriter,
        mir_make_operand(instr->data.construct.operands[1],
                         MIR_OPERAND_ROLE_ENV, MIR_OPERAND_USE_CONSUME, 1),
        ctx);
    break;
  case MIR_CONSTRUCT_LIST_EMPTY:
    break;
  }
}

void mir_instr_rewrite_operands(MirInstr *instr, MirOperandRewriter rewriter,
                                void *ctx) {
  if (!instr || !rewriter) {
    return;
  }

  switch (instr->kind) {
  case MIR_OP:
    for (size_t i = 0; i < instr->data.op.argc; i++) {
      instr->data.op.operands[i] =
          mir_rewrite_operand(instr, rewriter,
                              mir_make_operand(instr->data.op.operands[i],
                                               mir_op_operand_role(instr, i),
                                               mir_op_operand_use(instr, i), i),
                              ctx);
    }
    break;
  case MIR_PHI:
    for (size_t i = 0; i < instr->data.phi.incoming.len; i++) {
      instr->data.phi.incoming.items[i].value = mir_rewrite_operand(
          instr, rewriter,
          mir_make_operand(instr->data.phi.incoming.items[i].value,
                           MIR_OPERAND_ROLE_VALUE, MIR_OPERAND_USE_BORROW, i),
          ctx);
    }
    break;
  case MIR_CONSTRUCT:
    mir_rewrite_construct_operands(instr, rewriter, ctx);
    break;
  case MIR_EXTRACT:
    mir_rewrite_extract_operands(instr, rewriter, ctx);
    break;
  case MIR_CALL:
  case MIR_CORO_NEW:
  case MIR_CORO_NEXT:
    instr->data.call.callee = mir_rewrite_operand(
        instr, rewriter,
        mir_make_operand(instr->data.call.callee, MIR_OPERAND_ROLE_CALLEE,
                         MIR_OPERAND_USE_BORROW, 0),
        ctx);
    for (size_t i = 0; i < instr->data.call.operands.len; i++) {
      instr->data.call.operands.items[i] = mir_rewrite_operand(
          instr, rewriter,
          mir_make_operand(instr->data.call.operands.items[i],
                           MIR_OPERAND_ROLE_VALUE,
                           mir_call_operand_use(instr, i), i),
          ctx);
    }
    break;
  case MIR_CORO_RESET:
    instr->data.call.callee = mir_rewrite_operand(
        instr, rewriter,
        mir_make_operand(instr->data.call.callee, MIR_OPERAND_ROLE_VALUE,
                         MIR_OPERAND_USE_CONSUME, 0),
        ctx);
    break;
  default:
    break;
  }
}

MirValueId mir_const_int(MirBuilder *builder, Type *type, Ast *origin,
                         int value) {
  return mir_emit_const(
      builder, (MirConst){.kind = MIR_CONST_KIND_INT, .as.int_value = value},
      type, origin);
}

MirValueId mir_const_uint64(MirBuilder *builder, Type *type, Ast *origin,
                            uint64_t value) {
  return mir_emit_const(
      builder,
      (MirConst){.kind = MIR_CONST_KIND_UINT64, .as.uint64_value = value}, type,
      origin);
}

MirValueId mir_const_float(MirBuilder *builder, Type *type, Ast *origin,
                           float value) {
  return mir_emit_const(
      builder,
      (MirConst){.kind = MIR_CONST_KIND_FLOAT, .as.float_value = value}, type,
      origin);
}

MirValueId mir_const_double(MirBuilder *builder, Type *type, Ast *origin,
                            double value) {
  return mir_emit_const(
      builder,
      (MirConst){.kind = MIR_CONST_KIND_DOUBLE, .as.double_value = value}, type,
      origin);
}

MirValueId mir_const_char(MirBuilder *builder, Type *type, Ast *origin,
                          char value) {
  return mir_emit_const(
      builder, (MirConst){.kind = MIR_CONST_KIND_CHAR, .as.char_value = value},
      type, origin);
}

MirValueId mir_const_bool(MirBuilder *builder, Type *type, Ast *origin,
                          bool value) {
  return mir_emit_const(
      builder, (MirConst){.kind = MIR_CONST_KIND_BOOL, .as.bool_value = value},
      type, origin);
}

MirValueId mir_const_string(MirBuilder *builder, Type *type, Ast *origin,
                            const char *chars, size_t len) {
  if (!chars) {
    len = 0;
  }
  return mir_emit_const(
      builder,
      (MirConst){
          .kind = MIR_CONST_KIND_STRING,
          .as.string_value =
              {
                  .chars =
                      builder && builder->fn && chars
                          ? mir_arena_strndup(builder->fn->arena, chars, len)
                          : NULL,
                  .len = len,
              },
      },
      type, origin);
}

MirValueId mir_const_void(MirBuilder *builder, Type *type, Ast *origin) {
  return mir_emit_const(builder, (MirConst){.kind = MIR_CONST_KIND_VOID}, type,
                        origin);
}

MirValueId mir_const_undef(MirBuilder *builder, Type *type, Ast *origin) {
  return mir_emit_const(builder, (MirConst){.kind = MIR_CONST_KIND_UNDEF}, type,
                        origin);
}

static MirValueId mir_extract_field(MirBuilder *builder, Type *type,
                                    Ast *origin, MirValueId value, size_t index,
                                    const char *name);

static Type *mir_coroutine_instance_yield_type(Type *type) {
  if (!type || !is_coroutine_type(type) || !type->data.T_CONS.args ||
      type->data.T_CONS.num_args < 1) {
    return NULL;
  }
  return type->data.T_CONS.args[0];
}

MirValueId mir_coro_next(MirBuilder *builder, Ast *origin, MirValueId coroutine,
                         Type *coroutine_type) {
  Type *yield_type = mir_coroutine_instance_yield_type(coroutine_type);
  if (!builder || coroutine == MIR_NO_VALUE || !yield_type) {
    return MIR_NO_VALUE;
  }

  MirInstr instr =
      mir_make_instr(MIR_CORO_NEXT, create_option_type(yield_type), origin);
  mir_emit_call_init(&instr, coroutine, NULL, coroutine_type);
  return mir_builder_append_instr(builder, instr);
}

MirValueId mir_coro_reset(MirBuilder *builder, Ast *origin,
                          MirValueId coroutine, Type *coroutine_type) {
  if (!builder || coroutine == MIR_NO_VALUE ||
      !mir_coroutine_instance_yield_type(coroutine_type)) {
    return MIR_NO_VALUE;
  }

  MirInstr instr = mir_make_instr(MIR_CORO_RESET, coroutine_type, origin);
  mir_emit_call_init(&instr, coroutine, NULL, coroutine_type);
  return mir_builder_append_instr(builder, instr);
}

void mir_builder_set_yield(MirBuilder *builder, MirValueId value,
                           MirBlockId resume) {
  if (!builder || !builder->block) {
    return;
  }

  builder->block->term = (MirTerminator){
      .kind = MIR_TERM_YIELD,
      .value = value,
      .cond = MIR_NO_VALUE,
      .target = resume,
      .then_block = MIR_NO_BLOCK,
      .else_block = MIR_NO_BLOCK,
  };
}

static void mir_builder_set_coro_restart(MirBuilder *builder, MirBlockId target,
                                         MirValueIdVec args) {
  if (!builder || !builder->block) {
    return;
  }

  builder->block->term = (MirTerminator){
      .kind = MIR_TERM_CORO_RESTART,
      .value = MIR_NO_VALUE,
      .cond = MIR_NO_VALUE,
      .target = target,
      .then_block = MIR_NO_BLOCK,
      .else_block = MIR_NO_BLOCK,
      .args = args,
  };
}

void mir_builder_set_coro_done(MirBuilder *builder) {
  if (!builder || !builder->block) {
    return;
  }

  builder->block->term = (MirTerminator){
      .kind = MIR_TERM_CORO_DONE,
      .value = MIR_NO_VALUE,
      .cond = MIR_NO_VALUE,
      .target = MIR_NO_BLOCK,
      .then_block = MIR_NO_BLOCK,
      .else_block = MIR_NO_BLOCK,
  };
}

static void mir_builder_set_coro_done_if_open(MirBuilder *builder) {
  if (!builder || !builder->block ||
      builder->block->term.kind != MIR_TERM_NONE) {
    return;
  }
  mir_builder_set_coro_done(builder);
}

static const char *mir_current_source_function_name(MirBuilder *builder) {
  if (!builder || !builder->fn) {
    return NULL;
  }

  Ast *origin = builder->fn->origin;
  if (origin && origin->tag == AST_LAMBDA &&
      origin->data.AST_LAMBDA.fn_name.chars) {
    return origin->data.AST_LAMBDA.fn_name.chars;
  }

  return builder->fn->name;
}

static bool mir_is_recursive_coro_yield(MirBuilder *builder, Ast *expr) {
  if (!builder || !expr || expr->tag != AST_APPLICATION ||
      !expr->data.AST_APPLICATION.function ||
      expr->data.AST_APPLICATION.function->tag != AST_IDENTIFIER) {
    return false;
  }

  const char *self_name = mir_current_source_function_name(builder);
  const char *callee_name =
      expr->data.AST_APPLICATION.function->data.AST_IDENTIFIER.value;
  return self_name && callee_name && strcmp(self_name, callee_name) == 0;
}

static bool mir_application_is_void_call(Ast *app, Type *fn_type) {
  return app && app->tag == AST_APPLICATION &&
         app->data.AST_APPLICATION.len == 1 && app->data.AST_APPLICATION.args &&
         app->data.AST_APPLICATION.args->tag == AST_VOID && fn_type &&
         is_void_func(fn_type);
}

static bool mir_application_has_only_void_arg(Ast *app) {
  return app && app->tag == AST_APPLICATION &&
         (app->data.AST_APPLICATION.len == 0 ||
          (app->data.AST_APPLICATION.len == 1 &&
           app->data.AST_APPLICATION.args &&
           app->data.AST_APPLICATION.args->tag == AST_VOID));
}

static bool mir_collect_restart_args(MirBuilder *builder, Ast *app, MirCtx *ctx,
                                     MirValueIdVec *args) {
  if (!builder || !builder->fn || !app || app->tag != AST_APPLICATION ||
      !args) {
    return false;
  }

  if (mir_application_is_void_call(app, builder->fn->type)) {
    return true;
  }

  for (size_t i = 0; i < app->data.AST_APPLICATION.len; i++) {
    Ast *arg_ast = app->data.AST_APPLICATION.args + i;
    MirValueId arg = mir_expr(builder, arg_ast, ctx);
    if (arg == MIR_NO_VALUE || !builder->block ||
        builder->block->term.kind != MIR_TERM_NONE) {
      return false;
    }
    mir_value_id_vec_push(builder->fn->arena, args, arg);
  }

  return true;
}

static MirValueId mir_yield_expr(MirBuilder *builder, Ast *ast, MirCtx *ctx) {
  if (!builder || !ast || ast->tag != AST_YIELD) {
    return MIR_NO_VALUE;
  }

  Ast *yield_expr = ast->data.AST_YIELD.expr;
  if (is_coroutine_constructor_type(builder->fn ? builder->fn->type : NULL) &&
      mir_is_recursive_coro_yield(builder, yield_expr)) {
    MirValueIdVec args = {0};
    if (!mir_collect_restart_args(builder, yield_expr, ctx, &args)) {
      return MIR_NO_VALUE;
    }
    mir_builder_set_coro_restart(builder, 0, args);
    return MIR_NO_VALUE;
  }

  MirValueId yielded = ast->data.AST_YIELD.expr
                           ? mir_expr(builder, ast->data.AST_YIELD.expr, ctx)
                           : mir_const_void(builder, &t_void, ast);

  if (yielded == MIR_NO_VALUE || !builder->block) {
    return MIR_NO_VALUE;
  }

  Type *yielded_type = yield_expr ? yield_expr->type : NULL;
  if (!is_coroutine_type(yielded_type)) {
    yielded_type = mir_function_value_type(builder->fn, yielded);
  }
  Type *inner_yield_type = mir_coroutine_instance_yield_type(yielded_type);
  if (inner_yield_type) {
    Type *next_type = create_option_type(inner_yield_type);
    Type *some_type = next_type && next_type->data.T_CONS.args
                          ? next_type->data.T_CONS.args[0]
                          : NULL;
    if (!some_type) {
      return MIR_NO_VALUE;
    }

    MirBlock *check = mir_function_add_block(builder->fn, "yield_from.check");
    MirBlock *value = mir_function_add_block(builder->fn, "yield_from.value");
    MirBlock *resume = mir_function_add_block(builder->fn, "yield_from.resume");
    MirBlock *exit = mir_function_add_block(builder->fn, "yield_from.exit");
    if (!check || !value || !resume || !exit) {
      return MIR_NO_VALUE;
    }

    mir_builder_set_br(builder, check->id);

    mir_builder_position_at_end(builder, check);
    MirValueId next = mir_coro_next(builder, yield_expr, yielded, yielded_type);
    MirValueId tag = mir_variant_tag(builder, yield_expr, next);
    MirValueId is_some =
        mir_tag_eq(builder, yield_expr, tag, 0, TYPE_NAME_SOME);
    if (next == MIR_NO_VALUE || tag == MIR_NO_VALUE ||
        is_some == MIR_NO_VALUE) {
      return MIR_NO_VALUE;
    }
    mir_builder_set_cond(builder, is_some, value->id, exit->id);

    mir_builder_position_at_end(builder, value);
    MirValueId payload = mir_variant_payload(builder, yield_expr, next,
                                             some_type, 0, TYPE_NAME_SOME);
    MirValueId yielded_value = mir_extract_field(builder, inner_yield_type,
                                                 yield_expr, payload, 0, NULL);
    if (payload == MIR_NO_VALUE || yielded_value == MIR_NO_VALUE) {
      return MIR_NO_VALUE;
    }
    mir_builder_set_yield(builder, yielded_value, resume->id);

    mir_builder_position_at_end(builder, resume);
    mir_builder_set_br(builder, check->id);

    mir_builder_position_at_end(builder, exit);
    return mir_const_void(builder, &t_void, ast);
  }

  MirBlock *resume = mir_function_add_block(builder->fn, "yield.resume");
  if (!resume) {
    return MIR_NO_VALUE;
  }

  mir_builder_set_yield(builder, yielded, resume->id);
  mir_builder_position_at_end(builder, resume);

  // Just a sequencing value so mir_body keeps lowering later statements.
  // Do not treat this as the coroutine function's return value.
  return yielded;
}

MirValueId mir_phi(MirBuilder *builder, Type *type, Ast *origin,
                   MirPhiIncomingVec incoming) {
  if (!builder || !type || incoming.len == 0) {
    return MIR_NO_VALUE;
  }

  MirInstr instr = mir_make_instr(MIR_PHI, type, origin);
  instr.data.phi.incoming = incoming;
  return mir_builder_append_instr(builder, instr);
}

MirValueId mir_tuple(MirBuilder *builder, Type *type, Ast *origin,
                     MirValueIdVec items) {
  return mir_emit_construct_items(builder, MIR_CONSTRUCT_TUPLE, type, origin,
                                  items);
}

MirValueId mir_tuple_get(MirBuilder *builder, Type *type, Ast *origin,
                         MirValueId tuple, size_t index) {
  return mir_emit_extract_field(builder, type, origin, tuple, index, NULL);
}

MirValueId mir_variant(MirBuilder *builder, Type *type, Ast *origin,
                       Type *constructor_type, int constructor_index,
                       const char *constructor_name, MirValueIdVec fields) {
  if (!constructor_type || constructor_index < 0 || !constructor_name) {
    return MIR_NO_VALUE;
  }
  MirInstr instr = mir_make_instr(MIR_CONSTRUCT, type, origin);
  instr.data.construct.kind = MIR_CONSTRUCT_VARIANT;
  instr.data.construct.constructor_type = constructor_type;
  instr.data.construct.constructor_index = constructor_index;
  instr.data.construct.constructor_name = constructor_name;
  instr.data.construct.items = fields;
  return mir_builder_append_instr(builder, instr);
}

MirValueId mir_variant_tag(MirBuilder *builder, Ast *origin, MirValueId value) {
  return mir_emit_extract(builder, MIR_EXTRACT_VARIANT_TAG, &t_char, origin,
                          value);
}

MirValueId mir_tag_eq(MirBuilder *builder, Ast *origin, MirValueId tag,
                      int constructor_index, const char *constructor_name) {
  if (tag == MIR_NO_VALUE || constructor_index < 0) {
    return MIR_NO_VALUE;
  }
  MirInstr instr = mir_make_instr(MIR_OP, &t_bool, origin);
  instr.data.op.kind = MIR_OP_KIND_TAG_EQ;
  instr.data.op.argc = 1;
  instr.data.op.operands[0] = tag;
  instr.data.op.constructor_index = constructor_index;
  instr.data.op.constructor_name = constructor_name;
  return mir_builder_append_instr(builder, instr);
}

MirValueId mir_variant_payload(MirBuilder *builder, Ast *origin,
                               MirValueId value, Type *constructor_type,
                               int constructor_index,
                               const char *constructor_name) {
  if (value == MIR_NO_VALUE || !constructor_type || constructor_index < 0) {
    return MIR_NO_VALUE;
  }
  MirInstr instr = mir_make_instr(MIR_EXTRACT, constructor_type, origin);
  instr.data.extract.kind = MIR_EXTRACT_VARIANT_PAYLOAD;
  instr.data.extract.value = value;
  instr.data.extract.constructor_type = constructor_type;
  instr.data.extract.constructor_index = constructor_index;
  instr.data.extract.constructor_name = constructor_name;
  return mir_builder_append_instr(builder, instr);
}

MirValueId mir_list_empty(MirBuilder *builder, Type *type, Ast *origin) {
  if (!type || !is_list_type(type)) {
    return MIR_NO_VALUE;
  }
  return mir_emit_construct(builder, MIR_CONSTRUCT_LIST_EMPTY, type, origin);
}

MirValueId mir_list_cons(MirBuilder *builder, Type *type, Ast *origin,
                         MirValueId head, MirValueId tail) {
  if (!type || !is_list_type(type)) {
    return MIR_NO_VALUE;
  }
  return mir_emit_construct_ops2(builder, MIR_CONSTRUCT_LIST_CONS, type, origin,
                                 head, tail);
}

MirValueId mir_list_is_empty(MirBuilder *builder, Ast *origin,
                             MirValueId list) {
  return mir_emit_op1(builder, MIR_OP_KIND_LIST_IS_EMPTY, &t_bool, origin,
                      list);
}

MirValueId mir_list_head(MirBuilder *builder, Type *type, Ast *origin,
                         MirValueId list) {
  if (!type) {
    return MIR_NO_VALUE;
  }
  return mir_emit_extract(builder, MIR_EXTRACT_LIST_HEAD, type, origin, list);
}

MirValueId mir_list_tail(MirBuilder *builder, Type *type, Ast *origin,
                         MirValueId list) {
  if (!type || !is_list_type(type)) {
    return MIR_NO_VALUE;
  }
  return mir_emit_extract(builder, MIR_EXTRACT_LIST_TAIL, type, origin, list);
}

MirValueId mir_primitive_cast(MirBuilder *builder, Type *from_type,
                              Type *to_type, Ast *origin, MirValueId value) {
  if (value == MIR_NO_VALUE) {
    return MIR_NO_VALUE;
  }
  MirInstr instr = mir_make_instr(MIR_OP, to_type, origin);
  instr.data.op.kind = MIR_OP_KIND_CAST;
  instr.data.op.argc = 1;
  instr.data.op.operands[0] = value;
  instr.data.op.from_type = from_type;
  instr.data.op.to_type = to_type;
  return mir_builder_append_instr(builder, instr);
}

MirValueId mir_trunc_to_int(MirBuilder *builder, Type *from_type, Ast *origin,
                            MirValueId value) {
  if (value == MIR_NO_VALUE) {
    return MIR_NO_VALUE;
  }
  if (!from_type && builder && builder->fn) {
    from_type = mir_function_value_type(builder->fn, value);
  }
  if (from_type && from_type->kind == T_INT) {
    return value;
  }

  MirInstr instr = mir_make_instr(MIR_OP, &t_int, origin);
  instr.data.op.kind = MIR_OP_KIND_TRUNC_TO_INT;
  instr.data.op.argc = 1;
  instr.data.op.operands[0] = value;
  instr.data.op.from_type = from_type ? from_type : &t_num;
  instr.data.op.to_type = &t_int;
  return mir_builder_append_instr(builder, instr);
}

MirValueId mir_fn_ref(MirBuilder *builder, Type *type, Ast *origin,
                      MirFunction *fn) {
  if (!fn) {
    return MIR_NO_VALUE;
  }
  MirInstr instr = mir_make_instr(MIR_FN_REF, type, origin);
  instr.data.fn_ref.fn = fn;
  instr.data.fn_ref.name = fn->name;
  return mir_builder_append_instr(builder, instr);
}

MirValueId mir_ptr_offset(MirBuilder *builder, Type *ptr_type, Ast *origin,
                          MirValueId ptr, MirValueId index) {
  if (!builder || !ptr_type || !is_pointer_type(ptr_type)) {
    return MIR_NO_VALUE;
  }
  return mir_emit_op2(builder, MIR_OP_KIND_PTR_OFFSET, ptr_type, origin, ptr,
                      index);
}

static MirValueId mir_ptr_load_with_kind(MirBuilder *builder, MirOpKind kind,
                                         Type *type, Ast *origin,
                                         MirValueId ptr) {
  if (!builder || !type) {
    return MIR_NO_VALUE;
  }
  return mir_emit_op1(builder, kind, type, origin, ptr);
}

MirValueId mir_ptr_load(MirBuilder *builder, Type *type, Ast *origin,
                        MirValueId ptr) {
  return mir_ptr_load_with_kind(builder, MIR_OP_KIND_LOAD, type, origin, ptr);
}

MirValueId mir_ptr_load_owned(MirBuilder *builder, Type *type, Ast *origin,
                              MirValueId ptr) {
  return mir_ptr_load_with_kind(builder, MIR_OP_KIND_LOAD_OWNED, type, origin,
                                ptr);
}

MirValueId mir_ptr_store(MirBuilder *builder, Ast *origin, MirValueId ptr,
                         MirValueId value) {
  if (!builder) {
    return MIR_NO_VALUE;
  }
  return mir_emit_op2(builder, MIR_OP_KIND_STORE, &t_void, origin, ptr, value);
}

static MirValueId mir_closure_env(MirBuilder *builder, Type *type, Ast *origin,
                                  MirValueIdVec fields) {
  if (!builder || !type) {
    return MIR_NO_VALUE;
  }
  return mir_emit_construct_items(builder, MIR_CONSTRUCT_CLOSURE_ENV, type,
                                  origin, fields);
}

MirValueId mir_emit_closure(MirBuilder *builder, Type *type, Ast *origin,
                            MirValueId fn, MirValueId env,
                            MirFunction *impl_fn) {
  if (!builder || !type || fn == MIR_NO_VALUE || env == MIR_NO_VALUE ||
      !impl_fn) {
    return MIR_NO_VALUE;
  }
  MirInstr instr = mir_make_instr(MIR_CONSTRUCT, type, origin);
  instr.data.construct.kind = MIR_CONSTRUCT_CLOSURE;
  instr.data.construct.operands[0] = fn;
  instr.data.construct.operands[1] = env;
  instr.data.construct.impl_fn = impl_fn->id;
  instr.data.construct.impl_name = impl_fn->name;
  return mir_builder_append_instr(builder, instr);
}

static MirValueId mir_extract_field(MirBuilder *builder, Type *type,
                                    Ast *origin, MirValueId value, size_t index,
                                    const char *name) {
  if (!builder || !type) {
    return MIR_NO_VALUE;
  }
  return mir_emit_extract_field(builder, type, origin, value, index, name);
}

static MirValueId mir_closure_fn(MirBuilder *builder, Type *type, Ast *origin,
                                 MirValueId closure) {
  if (!builder || !type) {
    return MIR_NO_VALUE;
  }
  return mir_emit_extract(builder, MIR_EXTRACT_CLOSURE_FN, type, origin,
                          closure);
}

static MirValueId mir_closure_get_env(MirBuilder *builder, Type *type,
                                      Ast *origin, MirValueId closure) {
  if (!builder || !type) {
    return MIR_NO_VALUE;
  }
  return mir_emit_extract(builder, MIR_EXTRACT_CLOSURE_ENV, type, origin,
                          closure);
}

MirValueId mir_primitive_instr(MirBuilder *builder, MirPrimitiveOp op,
                               Type *type, Ast *origin,
                               const MirValueId *operands, size_t argc) {
  if (!builder || !type || !operands || argc == 0 ||
      argc > sizeof(((MirInstr *)0)->data.op.operands) /
                 sizeof(((MirInstr *)0)->data.op.operands[0])) {
    return MIR_NO_VALUE;
  }

  MirInstr instr = mir_make_instr(MIR_OP, type, origin);
  instr.data.op.kind = MIR_OP_KIND_PRIMITIVE;
  instr.data.op.primitive = op;
  instr.data.op.argc = (uint8_t)argc;
  for (size_t i = 0; i < argc; i++) {
    if (operands[i] == MIR_NO_VALUE) {
      return MIR_NO_VALUE;
    }
    instr.data.op.operands[i] = operands[i];
  }
  return mir_builder_append_instr(builder, instr);
}

static MirValueId mir_primitive_unary(MirBuilder *builder, MirPrimitiveOp op,
                                      Type *type, Ast *origin,
                                      MirValueId value) {
  MirValueId operands[] = {value};
  return mir_primitive_instr(builder, op, type, origin, operands, 1);
}

static MirValueId mir_primitive_binary(MirBuilder *builder, MirPrimitiveOp op,
                                       Type *type, Ast *origin, MirValueId lhs,
                                       MirValueId rhs) {
  MirValueId operands[] = {lhs, rhs};
  return mir_primitive_instr(builder, op, type, origin, operands, 2);
}

// Primitive arithmetic/equality wrappers. Each forwards to
// mir_primitive_binary (or mir_primitive_unary for lnot) with the matching
// MirPrimitiveOp; kept as named entry points so call sites read naturally and
// the result type is fixed for the comparison ops.

MirValueId mir_iadd(MirBuilder *builder, Type *type, Ast *origin,
                    MirValueId lhs, MirValueId rhs) {
  return mir_primitive_binary(builder, MIR_OP_IADD, type, origin, lhs, rhs);
}
MirValueId mir_uadd(MirBuilder *builder, Type *type, Ast *origin,
                    MirValueId lhs, MirValueId rhs) {
  return mir_primitive_binary(builder, MIR_OP_UADD, type, origin, lhs, rhs);
}
MirValueId mir_fadd(MirBuilder *builder, Type *type, Ast *origin,
                    MirValueId lhs, MirValueId rhs) {
  return mir_primitive_binary(builder, MIR_OP_FADD, type, origin, lhs, rhs);
}
MirValueId mir_isub(MirBuilder *builder, Type *type, Ast *origin,
                    MirValueId lhs, MirValueId rhs) {
  return mir_primitive_binary(builder, MIR_OP_ISUB, type, origin, lhs, rhs);
}
MirValueId mir_usub(MirBuilder *builder, Type *type, Ast *origin,
                    MirValueId lhs, MirValueId rhs) {
  return mir_primitive_binary(builder, MIR_OP_USUB, type, origin, lhs, rhs);
}
MirValueId mir_fsub(MirBuilder *builder, Type *type, Ast *origin,
                    MirValueId lhs, MirValueId rhs) {
  return mir_primitive_binary(builder, MIR_OP_FSUB, type, origin, lhs, rhs);
}
MirValueId mir_imul(MirBuilder *builder, Type *type, Ast *origin,
                    MirValueId lhs, MirValueId rhs) {
  return mir_primitive_binary(builder, MIR_OP_IMUL, type, origin, lhs, rhs);
}
MirValueId mir_umul(MirBuilder *builder, Type *type, Ast *origin,
                    MirValueId lhs, MirValueId rhs) {
  return mir_primitive_binary(builder, MIR_OP_UMUL, type, origin, lhs, rhs);
}
MirValueId mir_fmul(MirBuilder *builder, Type *type, Ast *origin,
                    MirValueId lhs, MirValueId rhs) {
  return mir_primitive_binary(builder, MIR_OP_FMUL, type, origin, lhs, rhs);
}
MirValueId mir_idiv(MirBuilder *builder, Type *type, Ast *origin,
                    MirValueId lhs, MirValueId rhs) {
  return mir_primitive_binary(builder, MIR_OP_IDIV, type, origin, lhs, rhs);
}
MirValueId mir_udiv(MirBuilder *builder, Type *type, Ast *origin,
                    MirValueId lhs, MirValueId rhs) {
  return mir_primitive_binary(builder, MIR_OP_UDIV, type, origin, lhs, rhs);
}
MirValueId mir_fdiv(MirBuilder *builder, Type *type, Ast *origin,
                    MirValueId lhs, MirValueId rhs) {
  return mir_primitive_binary(builder, MIR_OP_FDIV, type, origin, lhs, rhs);
}
MirValueId mir_imod(MirBuilder *builder, Type *type, Ast *origin,
                    MirValueId lhs, MirValueId rhs) {
  return mir_primitive_binary(builder, MIR_OP_IMOD, type, origin, lhs, rhs);
}
MirValueId mir_umod(MirBuilder *builder, Type *type, Ast *origin,
                    MirValueId lhs, MirValueId rhs) {
  return mir_primitive_binary(builder, MIR_OP_UMOD, type, origin, lhs, rhs);
}
MirValueId mir_fmod(MirBuilder *builder, Type *type, Ast *origin,
                    MirValueId lhs, MirValueId rhs) {
  return mir_primitive_binary(builder, MIR_OP_FMOD, type, origin, lhs, rhs);
}

MirValueId mir_ieq(MirBuilder *builder, Ast *origin, MirValueId lhs,
                   MirValueId rhs) {
  return mir_primitive_binary(builder, MIR_OP_IEQ, &t_bool, origin, lhs, rhs);
}
MirValueId mir_ueq(MirBuilder *builder, Ast *origin, MirValueId lhs,
                   MirValueId rhs) {
  return mir_primitive_binary(builder, MIR_OP_UEQ, &t_bool, origin, lhs, rhs);
}
MirValueId mir_feq(MirBuilder *builder, Ast *origin, MirValueId lhs,
                   MirValueId rhs) {
  return mir_primitive_binary(builder, MIR_OP_FEQ, &t_bool, origin, lhs, rhs);
}
MirValueId mir_ceq(MirBuilder *builder, Ast *origin, MirValueId lhs,
                   MirValueId rhs) {
  return mir_primitive_binary(builder, MIR_OP_CEQ, &t_bool, origin, lhs, rhs);
}
MirValueId mir_beq(MirBuilder *builder, Ast *origin, MirValueId lhs,
                   MirValueId rhs) {
  return mir_primitive_binary(builder, MIR_OP_BEQ, &t_bool, origin, lhs, rhs);
}

MirValueId mir_lnot(MirBuilder *builder, Ast *origin, MirValueId value) {
  return mir_primitive_unary(builder, MIR_OP_LNOT, &t_bool, origin, value);
}

MirBuiltinSymbol *mir_program_register_builtin(MirProgram *program,
                                               const char *name, Type *type,
                                               MirBuiltinHandler handler,
                                               void *data) {
  if (!program || !program->arena || !name || !handler) {
    return NULL;
  }

  // Builtins are a fixed core set. When a durable builtin cache is in use
  // (persistent REPL frame), allocate the MirBuiltinSymbol once (from the
  // durable arena) and reuse the same pointer across MirPrograms. This
  // keeps durable function bodies' MIR_CALL.builtin pointers valid after
  // their defining MirProgram is destroyed. Subsequent programs just
  // register the same durable pointer in their per-program ht.
  if (program->durable_builtins && program->durable_arena) {
    MirBuiltinSymbol *symbol = ht_get(program->durable_builtins, name);
    if (!symbol) {
      symbol = mir_arena_alloc(program->durable_arena, sizeof(MirBuiltinSymbol),
                               MIR_ALIGNOF(MirBuiltinSymbol));
      if (!symbol) {
        return NULL;
      }
      *symbol = (MirBuiltinSymbol){
          .name = mir_arena_strdup(program->durable_arena, name),
          .type = type,
          .handler = handler,
          .data = data,
          .kind = MIR_BUILTIN_SYMBOL_CORE,
          .function = MIR_NO_FUNCTION};
      mir_fn_summary_init(program->durable_arena, &symbol->summary, type);
      ht_set(program->durable_builtins, name, symbol);
    }
    symbol->type = type;
    symbol->handler = handler;
    symbol->data = data;
    symbol->kind = MIR_BUILTIN_SYMBOL_CORE;
    // Reset the per-program materialization cache (MirFunctionId); the
    // builtin is shared so a stale id from a prior program must not leak.
    symbol->function = MIR_NO_FUNCTION;
    ht_set(&program->builtins, name, symbol);
    return symbol;
  }

  MirBuiltinSymbol *symbol = mir_arena_alloc(
      program->arena, sizeof(MirBuiltinSymbol), MIR_ALIGNOF(MirBuiltinSymbol));
  if (!symbol) {
    return NULL;
  }

  *symbol = (MirBuiltinSymbol){.name = mir_arena_strdup(program->arena, name),
                               .type = type,
                               .handler = handler,
                               .data = data,
                               .kind = MIR_BUILTIN_SYMBOL_CORE,
                               .function = MIR_NO_FUNCTION};
  mir_fn_summary_init(program->arena, &symbol->summary, type);
  ht_set(&program->builtins, name, symbol);
  return symbol;
}

static void mir_builtin_set_param_uses(MirBuiltinSymbol *symbol,
                                       const MirOperandUse *uses, size_t len) {
  if (!symbol || !uses) {
    return;
  }
  for (size_t i = 0; i < len && i < symbol->summary.param_uses.len; i++) {
    symbol->summary.param_uses.items[i] = uses[i];
  }
}

static void mir_builtin_set_result(MirBuiltinSymbol *symbol,
                                   MirResultOwnership result) {
  if (symbol) {
    symbol->summary.result = result;
  }
}

MirBuiltinSymbol *mir_register_builtin(MirProgram *program, TypeEnv *entry,
                                       MirBuiltinHandler handler,
                                       MirBuiltinSymbolKind kind,
                                       const MirOperandUse *param_uses,
                                       size_t param_uses_len,
                                       MirResultOwnership result) {
  if (!entry) {
    return NULL;
  }

  MirBuiltinSymbol *symbol = mir_program_register_builtin(
      program, entry->name, entry->type, handler, NULL);
  if (!symbol) {
    return NULL;
  }

  symbol->kind = kind;
  MirArena *arena = program->durable_builtins && program->durable_arena
                        ? program->durable_arena
                        : program->arena;
  mir_fn_summary_init(arena, &symbol->summary, entry->type);
  mir_builtin_set_param_uses(symbol, param_uses, param_uses_len);
  mir_builtin_set_result(symbol, result);
  return symbol;
}

MirBuiltinSymbol *mir_program_lookup_builtin(MirProgram *program,
                                             const char *name) {
  if (!program || !name) {
    return NULL;
  }
  return ht_get(&program->builtins, name);
}

MirValueId mir_constructor_call(MirBuilder *builder, Ast *origin,
                                Type *result_type, const char *constructor_name,
                                Ast *args, size_t len, MirCtx *ctx) {
  if (!builder || !builder->fn || !constructor_name || !result_type ||
      result_type->kind != T_SUM || is_list_type(result_type)) {
    return MIR_NO_VALUE;
  }

  int constructor_index = -1;
  Type *constructor_type = mir_sum_constructor_by_name(
      result_type, constructor_name, &constructor_index);
  if (!constructor_type || constructor_index < 0 ||
      constructor_type->kind != T_CONS ||
      (size_t)constructor_type->data.T_CONS.num_args != len) {
    return MIR_NO_VALUE;
  }

  MirArena *arena = builder->fn->arena;
  MirValueIdVec fields = {0};
  for (size_t i = 0; i < len; i++) {
    MirValueId field = mir_expr(builder, args + i, ctx);
    if (field == MIR_NO_VALUE) {
      return MIR_NO_VALUE;
    }
    mir_value_id_vec_push(arena, &fields, field);
  }

  return mir_variant(builder, result_type, origin, constructor_type,
                     constructor_index, constructor_name, fields);
}

static bool mir_record_constructor_matches(Type *type, const char *name) {
  if (!type || type->kind != T_CONS || !name) {
    return false;
  }
  if (type->alias && CHARS_EQ(type->alias, name)) {
    return true;
  }
  return type->data.T_CONS.name && CHARS_EQ(type->data.T_CONS.name, name);
}

static MirValueId mir_record_constructor_call(MirBuilder *builder, Ast *origin,
                                              Type *result_type,
                                              const char *constructor_name,
                                              Ast *args, size_t len,
                                              MirCtx *ctx) {
  if (!builder || !builder->fn || !result_type ||
      !mir_record_constructor_matches(result_type, constructor_name) ||
      is_array_type(result_type) || is_list_type(result_type) ||
      is_pointer_type(result_type) || is_coroutine_type(result_type) ||
      (size_t)result_type->data.T_CONS.num_args != len) {
    return MIR_NO_VALUE;
  }

  MirArena *arena = builder->fn->arena;
  MirValueIdVec fields = {0};
  for (size_t i = 0; i < len; i++) {
    MirValueId field = mir_expr(builder, args + i, ctx);
    if (field == MIR_NO_VALUE) {
      return MIR_NO_VALUE;
    }
    mir_value_id_vec_push(arena, &fields, field);
  }

  return mir_tuple(builder, result_type, origin, fields);
}

static bool mir_type_has_type_vars(Type *type) {
  if (!type) {
    return false;
  }

  switch (type->kind) {
  case T_VAR:
    return true;
  case T_FN:
    return mir_type_has_type_vars(type->closure_meta) ||
           mir_type_has_type_vars(type->data.T_FN.from) ||
           mir_type_has_type_vars(type->data.T_FN.to);
  case T_CONS:
  case T_SUM:
    if (mir_type_has_type_vars(type->closure_meta)) {
      return true;
    }
    for (int i = 0; i < type->data.T_CONS.num_args; i++) {
      if (type->data.T_CONS.args &&
          mir_type_has_type_vars(type->data.T_CONS.args[i])) {
        return true;
      }
    }
    return false;
  default:
    return false;
  }
}

static const char *mir_symbol_sanitize(MirArena *arena, const char *text,
                                       const char *fallback) {
  if (!arena) {
    return NULL;
  }
  if (!text || !*text) {
    return mir_arena_strdup(arena, fallback ? fallback : "Type");
  }

  size_t len = strlen(text);
  char *out = mir_arena_alloc(arena, len + 1, MIR_ALIGNOF(char));
  if (!out) {
    return NULL;
  }

  size_t used = 0;
  for (size_t i = 0; i < len; i++) {
    unsigned char c = (unsigned char)text[i];
    if (isalnum(c) || c == '_') {
      out[used++] = (char)c;
    } else if (used > 0 && out[used - 1] != '_') {
      out[used++] = '_';
    }
  }

  while (used > 0 && out[used - 1] == '_') {
    used--;
  }

  if (used == 0) {
    return mir_arena_strdup(arena, fallback ? fallback : "Type");
  }

  out[used] = '\0';
  return out;
}

static const char *mir_type_symbol_fragment(MirArena *arena, Type *type) {
  if (!arena || !type) {
    return NULL;
  }

  switch (type->kind) {
  case T_INT:
    return "Int";
  case T_UINT64:
    return "Uint64";
  case T_NUM:
    return "Double";
  case T_CHAR:
    return "Char";
  case T_BOOL:
    return "Bool";
  case T_VOID:
    return "Void";
  case T_STRING:
    return "String";
  case T_EMPTY_LIST:
    return "EmptyList";
  case T_MODULE:
    return "Module";
  case T_VAR:
    if (type->data.T_VAR.name) {
      return mir_symbol_sanitize(arena, type->data.T_VAR.name, "TypeVar");
    }
    return mir_arena_printf(arena, "t%d", type->data.T_VAR.id);
  case T_RECURSIVE_REF:
    return mir_symbol_sanitize(arena, type->data.T_RECURSIVE_REF.name,
                               "RecursiveRef");
  case T_CONS:
  case T_SUM: {
    const char *name = type->alias ? type->alias : type->data.T_CONS.name;
    const char *fragment =
        mir_symbol_sanitize(arena, name, type->kind == T_SUM ? "Sum" : "Cons");
    for (int i = 0; i < type->data.T_CONS.num_args; i++) {
      Type *arg = type->data.T_CONS.args ? type->data.T_CONS.args[i] : NULL;
      const char *arg_fragment = mir_type_symbol_fragment(arena, arg);
      if (!arg_fragment) {
        return NULL;
      }
      // Dynamic reads distinguish records with the same layout but different labels.
      const char **names = type->data.T_CONS.names;
      if (names && names[i]) {
        fragment = mir_arena_printf(arena, "%s_%zu_%s", fragment,
                                    strlen(names[i]), names[i]);
      }
      fragment = mir_arena_printf(arena, "%s_%s", fragment, arg_fragment);
    }
    return fragment;
  }
  case T_FN: {
    const char *fragment = type->closure_meta ? "Closure" : "Fn";
    // Captured layouts distinguish callbacks with identical signatures.
    if (type->closure_meta) {
      const char *env = mir_type_symbol_fragment(arena, type->closure_meta);
      if (!env) {
        return NULL;
      }
      fragment = mir_arena_printf(arena, "%s_Env_%s", fragment, env);
    }
    Type *cur = type;
    while (cur && cur->kind == T_FN) {
      const char *arg_fragment =
          mir_type_symbol_fragment(arena, cur->data.T_FN.from);
      if (!arg_fragment) {
        return NULL;
      }
      fragment = mir_arena_printf(arena, "%s_%s", fragment, arg_fragment);
      cur = cur->data.T_FN.to;
    }
    const char *ret_fragment = mir_type_symbol_fragment(arena, cur);
    return ret_fragment
               ? mir_arena_printf(arena, "%s_%s", fragment, ret_fragment)
               : NULL;
  }
  }

  return "Type";
}

static const char *mir_specialized_function_name(MirArena *arena,
                                                 const char *base_name,
                                                 Type *callee_type) {
  if (!arena || !base_name || !callee_type ||
      mir_type_has_type_vars(callee_type)) {
    return NULL;
  }

  const char *name = mir_symbol_sanitize(arena, base_name, "anonymous");
  // Closure implementations also specialize on their hidden environment.
  if (callee_type->closure_meta) {
    const char *env =
        mir_type_symbol_fragment(arena, callee_type->closure_meta);
    if (!env) {
      return NULL;
    }
    name = mir_arena_printf(arena, "%s.Env_%s", name, env);
  }
  Type *cur = callee_type;
  while (cur && cur->kind == T_FN) {
    const char *arg_fragment =
        mir_type_symbol_fragment(arena, cur->data.T_FN.from);
    if (!arg_fragment) {
      return NULL;
    }
    name = mir_arena_printf(arena, "%s.%s", name, arg_fragment);
    cur = cur->data.T_FN.to;
  }

  const char *ret_fragment = mir_type_symbol_fragment(arena, cur);
  return ret_fragment ? mir_arena_printf(arena, "%s.%s", name, ret_fragment)
                      : NULL;
}

static MirInstr *mir_call_callee_fn_ref(MirBuilder *builder, MirInstr *call) {
  if (!builder || !builder->fn || !call || !mir_instr_is_call_like(call) ||
      call->data.call.builtin || call->data.call.callee == MIR_NO_VALUE) {
    return NULL;
  }

  MirInstr *callee_def =
      mir_function_find_def_instr(builder->fn, call->data.call.callee);
  if (!callee_def || callee_def->kind != MIR_FN_REF) {
    return NULL;
  }

  return callee_def;
}

static const char *mir_call_specialized_name(MirBuilder *builder,
                                             MirInstr *call) {
  MirInstr *callee_def = mir_call_callee_fn_ref(builder, call);
  if (!callee_def || !callee_def->data.fn_ref.name) {
    return NULL;
  }

  MirFunction *target = callee_def->data.fn_ref.fn;
  if (!target || !mir_type_has_type_vars(target->type)) {
    return NULL;
  }

  return mir_specialized_function_name(builder->fn->arena,
                                       callee_def->data.fn_ref.name,
                                       call->data.call.callee_type);
}

static MirFunction *mir_materialize_call_specialization(MirBuilder *builder,
                                                        MirInstr *call);
static MirFunction *mir_clone_specialized_function(MirProgram *program,
                                                   MirFunction *source,
                                                   const char *name,
                                                   Type *specialized_type,
                                                   Ast *origin);
static void mir_call_apply_callee_summary(MirBuilder *builder, MirInstr *call);
static Type *mir_call_type_from_operand_values(MirBuilder *builder,
                                               MirInstr *call,
                                               Type *result_type);
static Type *mir_infer_call_type(MirBuilder *builder, MirInstr *call,
                                 Type *signature);

typedef struct MirTypeSubst {
  int id;
  const char *name;
  Type *type;
  struct MirTypeSubst *next;
} MirTypeSubst;

static bool mir_type_var_matches(Type *var, MirTypeSubst *entry) {
  if (!var || var->kind != T_VAR || !entry) {
    return false;
  }
  if (var->data.T_VAR.id >= 0 && entry->id >= 0) {
    return var->data.T_VAR.id == entry->id;
  }
  return var->data.T_VAR.name && entry->name &&
         strcmp(var->data.T_VAR.name, entry->name) == 0;
}

static Type *mir_type_subst_lookup(MirTypeSubst *subst, Type *var) {
  for (MirTypeSubst *entry = subst; entry; entry = entry->next) {
    if (mir_type_var_matches(var, entry)) {
      return entry->type;
    }
  }
  return NULL;
}

static bool mir_collect_type_subst(MirArena *arena, MirTypeSubst **subst,
                                   Type *generic, Type *concrete);

static bool mir_type_subst_bind(MirArena *arena, MirTypeSubst **subst,
                                Type *var, Type *concrete) {
  if (!arena || !subst || !var || var->kind != T_VAR || !concrete) {
    return false;
  }

  Type *existing = mir_type_subst_lookup(*subst, var);
  if (existing) {
    if (types_equal(existing, concrete)) {
      return true;
    }
    // Concrete aliases must agree structurally across repeated parameters.
    return !mir_type_has_type_vars(existing) &&
           !mir_type_has_type_vars(concrete) &&
           mir_collect_type_subst(arena, subst, existing, concrete);
  }

  MirTypeSubst *entry =
      mir_arena_alloc(arena, sizeof(MirTypeSubst), MIR_ALIGNOF(MirTypeSubst));
  if (!entry) {
    return false;
  }

  *entry = (MirTypeSubst){.id = var->data.T_VAR.id,
                          .name = var->data.T_VAR.name,
                          .type = concrete,
                          .next = *subst};
  *subst = entry;
  return true;
}

static bool mir_collect_type_subst(MirArena *arena, MirTypeSubst **subst,
                                   Type *generic, Type *concrete) {
  if (!generic || !concrete) {
    return generic == concrete;
  }

  if (generic->kind == T_VAR) {
    return mir_type_subst_bind(arena, subst, generic, concrete);
  }

  if (generic->kind != concrete->kind) {
    return false;
  }

  switch (generic->kind) {
  case T_FN:
    if (generic->closure_meta &&
        !mir_collect_type_subst(arena, subst, generic->closure_meta,
                                concrete->closure_meta)) {
      return false;
    }
    return mir_collect_type_subst(arena, subst, generic->data.T_FN.from,
                                  concrete->data.T_FN.from) &&
           mir_collect_type_subst(arena, subst, generic->data.T_FN.to,
                                  concrete->data.T_FN.to);
  case T_CONS:
  case T_SUM:
    if (strcmp(generic->data.T_CONS.name, concrete->data.T_CONS.name) != 0 ||
        generic->data.T_CONS.num_args != concrete->data.T_CONS.num_args) {
      return false;
    }
    for (int i = 0; i < generic->data.T_CONS.num_args; i++) {
      Type *generic_arg =
          generic->data.T_CONS.args ? generic->data.T_CONS.args[i] : NULL;
      Type *concrete_arg =
          concrete->data.T_CONS.args ? concrete->data.T_CONS.args[i] : NULL;
      if (!mir_collect_type_subst(arena, subst, generic_arg, concrete_arg)) {
        return false;
      }
    }
    return mir_collect_type_subst(arena, subst, generic->closure_meta,
                                  concrete->closure_meta);
  default:
    return types_equal(generic, concrete);
  }
}

static Type *mir_substitute_type(MirArena *arena, MirTypeSubst *subst,
                                 Type *type) {
  if (!arena || !type) {
    return type;
  }

  if (type->kind == T_VAR) {
    Type *replacement = mir_type_subst_lookup(subst, type);
    return replacement ? replacement : type;
  }

  switch (type->kind) {
  case T_FN: {
    Type *copy = mir_arena_alloc(arena, sizeof(Type), MIR_ALIGNOF(Type));
    if (!copy) {
      return type;
    }
    *copy = *type;
    copy->data.T_FN.from =
        mir_substitute_type(arena, subst, type->data.T_FN.from);
    copy->data.T_FN.to = mir_substitute_type(arena, subst, type->data.T_FN.to);
    copy->closure_meta = mir_substitute_type(arena, subst, type->closure_meta);
    return copy;
  }
  case T_CONS:
  case T_SUM: {
    Type *copy = mir_arena_alloc(arena, sizeof(Type), MIR_ALIGNOF(Type));
    if (!copy) {
      return type;
    }
    *copy = *type;
    if (type->data.T_CONS.num_args > 0) {
      Type **args = mir_arena_alloc(
          arena, sizeof(Type *) * (size_t)type->data.T_CONS.num_args,
          MIR_ALIGNOF(Type *));
      if (!args) {
        return type;
      }
      for (int i = 0; i < type->data.T_CONS.num_args; i++) {
        Type *arg = type->data.T_CONS.args ? type->data.T_CONS.args[i] : NULL;
        args[i] = mir_substitute_type(arena, subst, arg);
      }
      copy->data.T_CONS.args = args;
    }
    copy->closure_meta = mir_substitute_type(arena, subst, type->closure_meta);
    return copy;
  }
  default:
    return type;
  }
}

static Type *mir_closure_callable_type(MirArena *arena, Type *closure_type) {
  if (!arena || !closure_type || !is_closure(closure_type) ||
      !closure_type->closure_meta) {
    return closure_type;
  }

  Type *callable_type = mir_substitute_type(arena, NULL, closure_type);
  if (callable_type && callable_type->kind == T_FN) {
    callable_type->closure_meta = NULL;
  }

  if (callable_type && callable_type->kind == T_FN &&
      callable_type->data.T_FN.from &&
      callable_type->data.T_FN.from->kind == T_VOID) {
    callable_type = callable_type->data.T_FN.to;
  }

  Type *impl_type = mir_arena_alloc(arena, sizeof(Type), MIR_ALIGNOF(Type));
  if (!impl_type) {
    return closure_type;
  }
  memset(impl_type, 0, sizeof(*impl_type));
  impl_type->kind = T_FN;
  impl_type->data.T_FN.from = closure_type->closure_meta;
  impl_type->data.T_FN.to = callable_type;
  impl_type->data.T_FN.attributes = closure_type->data.T_FN.attributes;
  return impl_type;
}

static MirFunction *mir_specialize_fn_ref_instr(MirProgram *program,
                                                MirInstr *fn_ref,
                                                Type *specialized_type) {
  if (!program || !fn_ref || fn_ref->kind != MIR_FN_REF ||
      !fn_ref->data.fn_ref.fn || !specialized_type ||
      mir_type_has_type_vars(specialized_type)) {
    return NULL;
  }

  fn_ref->type = specialized_type;

  MirFunction *target = fn_ref->data.fn_ref.fn;
  if (!target) {
    return NULL;
  }

  if (!mir_type_has_type_vars(target->type)) {
    return target;
  }

  const char *specialized_name = mir_specialized_function_name(
      program->arena,
      fn_ref->data.fn_ref.name ? fn_ref->data.fn_ref.name : target->name,
      specialized_type);
  MirFunction *specialized = mir_program_find_specialization(
      program, target, specialized_type, specialized_name);
  if (!specialized && specialized_name) {
    specialized = mir_clone_specialized_function(
        program, target, specialized_name, specialized_type, fn_ref->origin);
  }

  if (specialized) {
    fn_ref->data.fn_ref.fn = specialized;
    fn_ref->data.fn_ref.name = specialized->name;
  }
  return specialized;
}

static MirFunction *mir_specialize_closure_impl_fn_ref(MirProgram *program,
                                                       MirArena *arena,
                                                       MirInstr *fn_ref,
                                                       Type *closure_type,
                                                       Type **out_impl_type) {
  if (out_impl_type) {
    *out_impl_type = NULL;
  }
  if (!program || !program->arena || !fn_ref || fn_ref->kind != MIR_FN_REF ||
      !closure_type || !is_closure(closure_type) ||
      !closure_type->closure_meta) {
    return NULL;
  }

  // Callback signatures share the owning function's lifetime across REPL inputs.
  Type *impl_type = mir_closure_callable_type(arena, closure_type);
  if (out_impl_type) {
    *out_impl_type = impl_type;
  }
  if (!impl_type || mir_type_has_type_vars(impl_type)) {
    return NULL;
  }

  MirFunction *target = fn_ref->data.fn_ref.fn;
  Type *specialization_type =
      target && target->type && !is_closure(target->type) ? impl_type
                                                          : closure_type;
  return mir_specialize_fn_ref_instr(program, fn_ref, specialization_type);
}

Type *mir_function_value_type(MirFunction *fn, MirValueId value) {
  if (!fn || value == MIR_NO_VALUE || value >= fn->values.len) {
    return NULL;
  }
  return fn->values.items[value].type;
}

static void mir_function_set_value_type(MirFunction *fn, MirValueId value,
                                        Type *type) {
  if (!fn || value == MIR_NO_VALUE || value >= fn->values.len) {
    return;
  }
  fn->values.items[value].type = type;
  fn->values.items[value].callable_summary =
      mir_callable_summary_from_type(fn->arena, type);
}

static MirFunction *mir_specialize_captured_fn(MirBuilder *builder,
                                               MirValueId value,
                                               Type *expected_type) {
  if (!builder || !builder->program || !builder->fn || !expected_type ||
      expected_type->kind != T_FN || mir_type_has_type_vars(expected_type)) {
    return NULL;
  }

  MirInstr *value_def = mir_function_find_def_instr(builder->fn, value);
  MirInstr *fn_ref = value_def;
  MirInstr *closure_def = NULL;
  if (value_def && value_def->kind == MIR_CONSTRUCT &&
      value_def->data.construct.kind == MIR_CONSTRUCT_CLOSURE) {
    closure_def = value_def;
    fn_ref = mir_function_find_def_instr(builder->fn,
                                         value_def->data.construct.operands[0]);
  }
  if (!fn_ref || fn_ref->kind != MIR_FN_REF) {
    return NULL;
  }

  Type *impl_type = NULL;
  MirFunction *specialized = NULL;
  if (closure_def) {
    specialized = mir_specialize_closure_impl_fn_ref(
        builder->program, builder->fn->arena, fn_ref, expected_type, &impl_type);
  } else {
    impl_type =
        is_closure(expected_type)
            ? mir_closure_callable_type(builder->fn->arena, expected_type)
            : expected_type;
    specialized =
        mir_specialize_fn_ref_instr(builder->program, fn_ref, impl_type);
  }
  if (!specialized) {
    return NULL;
  }

  mir_function_set_value_type(builder->fn, fn_ref->result, impl_type);
  mir_function_set_value_callable_summary(builder->fn, fn_ref->result,
                                          &specialized->summary);
  if (closure_def) {
    closure_def->data.construct.impl_fn = specialized->id;
    closure_def->data.construct.impl_name = specialized->name;
  }
  return specialized;
}

static void mir_specialize_call_fn_ref_operands(MirBuilder *builder,
                                                MirInstr *call) {
  if (!builder || !builder->program || !builder->fn || !call ||
      !mir_instr_is_call_like(call) || !call->data.call.callee_type) {
    return;
  }

  Type *cursor = call->data.call.callee_type;
  for (size_t i = 0;
       i < call->data.call.operands.len && cursor && cursor->kind == T_FN;
       i++, cursor = cursor->data.T_FN.to) {
    Type *expected_type = cursor->data.T_FN.from;
    if (!expected_type || expected_type->kind != T_FN ||
        is_closure(expected_type) || mir_type_has_type_vars(expected_type)) {
      continue;
    }

    MirValueId operand = call->data.call.operands.items[i];
    MirInstr *fn_ref = mir_function_find_def_instr(builder->fn, operand);
    if (!fn_ref || fn_ref->kind != MIR_FN_REF) {
      continue;
    }

    MirFunction *specialized =
        mir_specialize_fn_ref_instr(builder->program, fn_ref, expected_type);
    mir_function_set_value_type(builder->fn, fn_ref->result, expected_type);
    if (specialized) {
      mir_function_set_value_callable_summary(builder->fn, fn_ref->result,
                                              &specialized->summary);
    }
  }
}

static MirValueId mir_remap_value(MirValueId *value_map, size_t value_map_len,
                                  MirValueId value) {
  if (value == MIR_NO_VALUE || !value_map || value >= value_map_len) {
    return MIR_NO_VALUE;
  }
  return value_map[value];
}

typedef struct {
  MirValueId *value_map;
  size_t value_map_len;
} MirRemapOperandCtx;

static MirValueId mir_remap_operand(MirInstr *instr, MirOperand operand,
                                    void *ctx) {
  (void)instr;
  MirRemapOperandCtx *remap = ctx;
  if (!remap) {
    return MIR_NO_VALUE;
  }
  return mir_remap_value(remap->value_map, remap->value_map_len, operand.value);
}

static MirInstr mir_clone_instr_with_subst(MirArena *arena, MirTypeSubst *subst,
                                           MirValueId *value_map,
                                           size_t value_map_len,
                                           const MirInstr *instr) {
  MirInstr clone = *instr;
  clone.result = MIR_NO_VALUE;
  clone.type = mir_substitute_type(arena, subst, instr->type);

  switch (instr->kind) {
  case MIR_PHI:
    clone.data.phi.incoming = (MirPhiIncomingVec){0};
    for (size_t i = 0; i < instr->data.phi.incoming.len; i++) {
      mir_phi_incoming_vec_push(arena, &clone.data.phi.incoming,
                                instr->data.phi.incoming.items[i]);
    }
    break;
  case MIR_OP:
    clone.data.op.from_type =
        mir_substitute_type(arena, subst, instr->data.op.from_type);
    clone.data.op.to_type =
        mir_substitute_type(arena, subst, instr->data.op.to_type);
    break;
  case MIR_EXTRACT:
    clone.data.extract.constructor_type =
        mir_substitute_type(arena, subst, instr->data.extract.constructor_type);
    break;
  case MIR_CONSTRUCT:
    clone.data.construct.constructor_type = mir_substitute_type(
        arena, subst, instr->data.construct.constructor_type);
    clone.data.construct.items = (MirValueIdVec){0};
    for (size_t i = 0; i < instr->data.construct.items.len; i++) {
      mir_value_id_vec_push(arena, &clone.data.construct.items,
                            instr->data.construct.items.items[i]);
    }
    break;
  case MIR_CALL:
  case MIR_CORO_NEW:
  case MIR_CORO_NEXT:
  case MIR_CORO_RESET:
    clone.data.call.callee_type =
        mir_substitute_type(arena, subst, instr->data.call.callee_type);
    clone.data.call.specialized_name = NULL;
    clone.data.call.specialized_fn = NULL;
    clone.data.call.operands = (MirValueIdVec){0};
    clone.data.call.operand_uses = (MirOperandUseVec){0};
    for (size_t i = 0; i < instr->data.call.operands.len; i++) {
      mir_value_id_vec_push(arena, &clone.data.call.operands,
                            instr->data.call.operands.items[i]);
      mir_operand_use_vec_push(arena, &clone.data.call.operand_uses,
                               mir_call_operand_use(instr, i));
    }
    break;
  default:
    break;
  }

  if (clone.kind != MIR_PHI) {
    MirRemapOperandCtx remap_ctx = {.value_map = value_map,
                                    .value_map_len = value_map_len};
    mir_instr_rewrite_operands(&clone, mir_remap_operand, &remap_ctx);
  }

  return clone;
}

static Type *mir_fn_type_from_args(MirArena *arena, Type **args, size_t len,
                                   Type *result_type);

static Type *mir_clone_call_type_from_source_operands(
    MirProgram *program, MirArena *arena, MirTypeSubst *subst,
    MirFunction *source, const MirInstr *instr, Type *result_type) {
  if (!program || !arena || !source || !instr ||
      !mir_instr_is_call_like(instr)) {
    return NULL;
  }

  size_t operand_count = instr->data.call.operands.len;
  Type **operand_types =
      operand_count ? mir_arena_alloc(arena, sizeof(Type *) * operand_count,
                                      MIR_ALIGNOF(Type *))
                    : NULL;
  if (operand_count && !operand_types) {
    return NULL;
  }

  for (size_t i = 0; i < operand_count; i++) {
    MirValueId source_value = instr->data.call.operands.items[i];
    Type *source_type = mir_function_value_type(source, source_value);
    if (!source_type) {
      return NULL;
    }
    operand_types[i] = mir_substitute_type(arena, subst, source_type);
  }

  return mir_fn_type_from_args(arena, operand_types, operand_count,
                               result_type);
}

static void mir_resolve_named_extract_field(MirFunction *fn, MirInstr *instr) {
  if (!fn || !instr || instr->kind != MIR_EXTRACT ||
      instr->data.extract.kind != MIR_EXTRACT_FIELD ||
      !instr->data.extract.name) {
    return;
  }

  Type *record_type = mir_function_value_type(fn, instr->data.extract.value);
  Type *record_view = mir_record_access_type_view(record_type);
  if ((!record_view || record_view->kind != T_CONS ||
       is_generic(record_view)) &&
      instr->origin && instr->origin->tag == AST_RECORD_ACCESS &&
      instr->origin->data.AST_RECORD_ACCESS.record) {
    record_view = mir_record_access_type_view(
        instr->origin->data.AST_RECORD_ACCESS.record->type);
  }
  if (!record_view || record_view->kind != T_CONS) {
    return;
  }

  bool has_named_fields = record_view->data.T_CONS.names != NULL;
  int member_index =
      get_struct_member_idx(instr->data.extract.name, record_view);
  if (member_index < 0 && !has_named_fields && !is_generic(record_view) &&
      instr->origin && instr->origin->tag == AST_RECORD_ACCESS) {
    member_index = instr->origin->data.AST_RECORD_ACCESS.index;
  }
  if (member_index < 0) {
    return;
  }
  if (member_index >= record_view->data.T_CONS.num_args) {
    return;
  }

  instr->data.extract.index = (size_t)member_index;
  if ((!instr->type || is_generic(instr->type)) &&
      record_view->data.T_CONS.args) {
    instr->type = record_view->data.T_CONS.args[member_index];
  }
}

static void mir_resolve_named_extract_fields(MirFunction *fn) {
  if (!fn) {
    return;
  }

  for (size_t i = 0; i < fn->blocks.len; i++) {
    MirBlock *block = fn->blocks.items ? fn->blocks.items[i] : NULL;
    if (!block) {
      continue;
    }
    for (size_t j = 0; j < block->instrs.len; j++) {
      MirInstr *instr = &block->instrs.items[j];
      if (instr->kind == MIR_EXTRACT &&
          instr->data.extract.kind == MIR_EXTRACT_FIELD) {
        mir_resolve_named_extract_field(fn, instr);
      }
    }
  }
}

static void mir_resolve_named_extract_fields_program(MirProgram *program) {
  if (!program) {
    return;
  }

  for (size_t i = program->imported_functions; i < program->functions.len; i++) {
    MirFunction *fn =
        program->functions.items ? program->functions.items[i] : NULL;
    mir_resolve_named_extract_fields(fn);
  }
}

static void mir_remap_deferred_phi_incomings(MirFunction *fn,
                                             MirValueId *value_map,
                                             size_t value_map_len) {
  if (!fn) {
    return;
  }

  MirRemapOperandCtx remap_ctx = {.value_map = value_map,
                                  .value_map_len = value_map_len};
  for (size_t i = 0; i < fn->blocks.len; i++) {
    MirBlock *block = fn->blocks.items[i];
    if (!block) {
      continue;
    }

    for (size_t j = 0; j < block->instrs.len; j++) {
      MirInstr *instr = &block->instrs.items[j];
      if (instr->kind == MIR_PHI) {
        mir_instr_rewrite_operands(instr, mir_remap_operand, &remap_ctx);
      }
    }
  }
}

static MirValueId *mir_reserve_clone_values(MirFunction *source, MirFunction *fn,
                                            MirTypeSubst *subst,
                                            MirValueId *value_map) {
  // Reserve forward references independently of instructions added by lowering.
  MirValueId *reserved = mir_arena_alloc(
      fn->arena, sizeof(MirValueId) * source->values.len, MIR_ALIGNOF(MirValueId));
  if (!reserved) {
    return NULL;
  }
  for (size_t i = 0; i < source->values.len; i++) {
    if (value_map[i] == MIR_NO_VALUE) {
      MirValue *value = &source->values.items[i];
      value_map[i] = mir_function_add_value(
          fn, mir_substitute_type(fn->arena, subst, value->type), value->origin);
    }
    reserved[i] = value_map[i];
  }
  return reserved;
}

static MirValueId mir_relocate_value(MirValueId value, MirRemapOperandCtx *ctx) {
  return value < ctx->value_map_len ? ctx->value_map[value] : value;
}

static MirValueId mir_relocate_operand(MirInstr *instr, MirOperand operand,
                                       void *ctx) {
  (void)instr;
  return mir_relocate_value(operand.value, ctx);
}

static bool mir_relocate_clone_values(MirFunction *fn, MirValueId *reserved,
                                      MirValueId *value_map, size_t len) {
  // Resolve reserved references once all actual results are known.
  MirValueId *relocations = mir_arena_alloc(
      fn->arena, sizeof(MirValueId) * len, MIR_ALIGNOF(MirValueId));
  if (!relocations) {
    return false;
  }
  for (size_t i = 0; i < len; i++) {
    relocations[reserved[i]] = value_map[i];
  }
  MirRemapOperandCtx ctx = {.value_map = relocations, .value_map_len = len};
  for (size_t i = 0; i < fn->blocks.len; i++) {
    MirBlock *block = fn->blocks.items[i];
    for (size_t j = 0; j < block->instrs.len; j++) {
      mir_instr_rewrite_operands(&block->instrs.items[j], mir_relocate_operand,
                                &ctx);
    }
    block->term.value = mir_relocate_value(block->term.value, &ctx);
    block->term.cond = mir_relocate_value(block->term.cond, &ctx);
    for (size_t j = 0; j < block->term.args.len; j++) {
      block->term.args.items[j] =
          mir_relocate_value(block->term.args.items[j], &ctx);
    }
  }
  return true;
}

static void mir_split_returned_calls(MirBuilder *builder, MirInstr *call) {
  // Call the factory first, then apply remaining arguments to its closure.
  Type *cursor = call->data.call.callee_type;
  for (size_t i = 1; i < call->data.call.operands.len && cursor &&
                     cursor->kind == T_FN; i++) {
    cursor = cursor->data.T_FN.to;
    if (!cursor || !is_closure(cursor) || mir_type_has_type_vars(cursor)) {
      continue;
    }

    MirInstr first = *call;
    first.type = cursor;
    first.data.call.operands.len = i;
    first.data.call.operand_uses.len = i;
    mir_call_apply_callee_summary(builder, &first);
    MirValueId closure = mir_builder_append_instr(builder, first);
    Type *impl = mir_closure_callable_type(builder->fn->arena, cursor);
    MirValueId env = mir_closure_get_env(builder, cursor->closure_meta,
                                        call->origin, closure);
    MirValueId callee = mir_closure_fn(builder, impl, call->origin, closure);
    MirValueIdVec operands = {0};
    MirOperandUseVec uses = {0};
    mir_value_id_vec_push(builder->fn->arena, &operands, env);
    mir_operand_use_vec_push(builder->fn->arena, &uses, MIR_OPERAND_USE_BORROW);
    for (size_t k = i; k < call->data.call.operands.len; k++) {
      mir_value_id_vec_push(builder->fn->arena, &operands,
                            call->data.call.operands.items[k]);
      mir_operand_use_vec_push(
          builder->fn->arena, &uses,
          k < call->data.call.operand_uses.len
              ? call->data.call.operand_uses.items[k]
              : MIR_OPERAND_USE_CONSUME);
    }
    call->data.call.callee = callee;
    call->data.call.callee_type = impl;
    call->data.call.operands = operands;
    call->data.call.operand_uses = uses;
    cursor = impl;
    i = 0;
  }
}

static MirFunction *mir_clone_specialized_function(MirProgram *program,
                                                   MirFunction *source,
                                                   const char *name,
                                                   Type *specialized_type,
                                                   Ast *origin) {
  if (!program || !source || !name || !specialized_type) {
    return NULL;
  }

  // Later REPL inputs must register specializations of imported templates too.
  bool imported = source->id < program->imported_functions &&
                  program->functions.items[source->id] == source;
  MirArena *fn_arena = program->arena;
  if (program->durable_arena && (imported || source->arena == program->durable_arena)) {
    fn_arena = program->durable_arena;
  }
  Type *fn_type = fn_arena == program->durable_arena
                      ? deep_copy_type(specialized_type)
                      : specialized_type;

  MirTypeSubst *subst = NULL;
  if (!mir_collect_type_subst(program->arena, &subst, source->type, fn_type)) {
    if (!program->had_error) {
      MirBuilder diagnostic = {.program = program, .fn = source};
      mir_builder_error_at(&diagnostic, origin ? origin : source->origin,
                           "cannot specialize `%s` as `%s`: incompatible types",
                           source->name, name);
      fputs("  generic: ", stderr);
      print_type_to_stream(source->type, stderr);
      fputs("\n  requested: ", stderr);
      print_type_to_stream(fn_type, stderr);
      fputc('\n', stderr);
    }
    return NULL;
  }

  MirFunction *fn = mir_program_add_function_arena(program, name, fn_type,
                                                   source->origin, fn_arena);
  if (!fn) {
    return NULL;
  }
  fn->is_extern = source->is_extern;
  fn->metadata = source->metadata;
  fn->specialization_of = source;
  fn->specialization_type = fn_type;
  fn->definition_module = source->definition_module;

  if (source->is_extern) {
    mir_function_add_extern_params(fn, fn_type, source->origin);
    return fn;
  }

  size_t value_map_len = source->values.len;
  MirValueId *value_map =
      mir_arena_alloc(program->arena, sizeof(MirValueId) * value_map_len,
                      MIR_ALIGNOF(MirValueId));
  if (!value_map && value_map_len > 0) {
    return fn;
  }
  for (size_t i = 0; i < value_map_len; i++) {
    value_map[i] = MIR_NO_VALUE;
  }

  Type *specialized_param_cursor = fn_type;
  for (size_t i = 0; i < source->params.len; i++) {
    MirParam *param = &source->params.items[i];
    Type *param_type = NULL;
    if (param->name && strcmp(param->name, "$env") == 0) {
      /* The synthetic closure-env param is not a link in the function's
         curried T_FN type chain (it lives in closure_meta). Typing it from
         the cursor would steal the first real parameter's type and emit
         field extractions against a non-tuple env. Use the substituted env
         type instead, and only consume the cursor when the specialization
         type itself carries the env as its first link (impl_type shape). */
      // Parameter types must outlive later REPL calls to durable functions.
      Type *env_type = is_closure(fn_type) && fn_type->closure_meta
                           ? fn_type->closure_meta
                           : mir_substitute_type(fn_arena, subst, param->type);
      if (specialized_param_cursor && specialized_param_cursor->kind == T_FN &&
          specialized_param_cursor->data.T_FN.from &&
          types_equal(specialized_param_cursor->data.T_FN.from, env_type)) {
        param_type = specialized_param_cursor->data.T_FN.from;
        specialized_param_cursor = specialized_param_cursor->data.T_FN.to;
      } else {
        param_type = env_type;
      }
    } else {
      if (specialized_param_cursor && specialized_param_cursor->kind == T_FN) {
        param_type = specialized_param_cursor->data.T_FN.from;
        specialized_param_cursor = specialized_param_cursor->data.T_FN.to;
      }
      if (!param_type) {
        param_type = mir_substitute_type(fn_arena, subst, param->type);
      }
    }
    MirValueId value =
        mir_function_add_param(fn, param->name, param_type, param->origin);
    mir_function_set_param_use(fn, i, mir_function_param_use(source, i));
    if (!param_type || param_type->kind != T_FN) {
      mir_function_set_value_callable_summary(
          fn, value, mir_value_callable_summary(source, param->value));
    }
    if (param->value < value_map_len) {
      value_map[param->value] = value;
    }
  }

  MirValueId *reserved = mir_reserve_clone_values(source, fn, subst, value_map);
  if (!reserved) {
    return NULL;
  }

  for (size_t i = 0; i < source->blocks.len; i++) {
    MirBlock *source_block = source->blocks.items[i];
    MirBlock *block = mir_function_add_block(
        fn, source_block && source_block->name ? source_block->name : "bb");
    if (!source_block || !block) {
      continue;
    }

    MirBuilder builder;
    mir_builder_init(&builder, program, fn);
    mir_builder_position_at_end(&builder, block);

    for (size_t j = 0; j < source_block->instrs.len; j++) {
      MirInstr *instr = &source_block->instrs.items[j];
      MirInstr clone = mir_clone_instr_with_subst(fn_arena, subst, value_map,
                                                  value_map_len, instr);

      MirValueId result = MIR_NO_VALUE;
      if (clone.kind == MIR_FN_REF && clone.data.fn_ref.fn == source &&
          !mir_type_has_type_vars(fn_type)) {
        clone.type = mir_closure_callable_type(fn_arena, fn_type);
        clone.data.fn_ref.fn = fn;
        clone.data.fn_ref.name = fn->name;
      }
      // Calls specialize from actual operands so forwarded closures keep their ABI.
      if (clone.kind == MIR_CONSTRUCT &&
          clone.data.construct.kind == MIR_CONSTRUCT_CLOSURE_ENV &&
          clone.type && clone.type->kind == T_CONS) {
        // Captured callbacks carry an environment as well as a function pointer.
        for (size_t k = 0; k < clone.data.construct.items.len; k++) {
          if (k < (size_t)clone.type->data.T_CONS.num_args) {
            mir_specialize_captured_fn(
                &builder, clone.data.construct.items.items[k],
                clone.type->data.T_CONS.args[k]);
          }
          Type *actual = mir_function_value_type(
              fn, clone.data.construct.items.items[k]);
          if (actual && k < (size_t)clone.type->data.T_CONS.num_args) {
            clone.type->data.T_CONS.args[k] = actual;
          }
        }
      }
      if (clone.kind == MIR_CONSTRUCT &&
          clone.data.construct.kind == MIR_CONSTRUCT_CLOSURE && clone.type &&
          is_closure(clone.type) && clone.type->closure_meta &&
          !mir_type_has_type_vars(clone.type)) {
        clone.type->closure_meta = mir_function_value_type(
            fn, clone.data.construct.operands[1]);
        Type *impl_type = NULL;
        MirInstr *fn_ref =
            mir_function_find_def_instr(fn, clone.data.construct.operands[0]);
        MirFunction *impl = mir_specialize_closure_impl_fn_ref(
            program, fn_arena, fn_ref, clone.type, &impl_type);
        if (fn_ref && impl_type && !mir_type_has_type_vars(impl_type)) {
          fn_ref->type = impl_type;
          mir_function_set_value_type(fn, fn_ref->result, impl_type);
        }
        if (impl) {
          clone.data.construct.impl_fn = impl->id;
          clone.data.construct.impl_name = impl->name;
        }
      }
      if (clone.kind == MIR_EXTRACT &&
          clone.data.extract.kind == MIR_EXTRACT_FIELD) {
        mir_resolve_named_extract_field(fn, &clone);
        Type *record = mir_function_value_type(fn, clone.data.extract.value);
        // Array header fields retain their types, independent of element type.
        if (record && record->kind == T_CONS && !is_array_type(record) &&
            record->data.T_CONS.args &&
            clone.data.extract.index < (size_t)record->data.T_CONS.num_args) {
          clone.type = record->data.T_CONS.args[clone.data.extract.index];
        }
      }
      if (mir_instr_is_call_like(&clone)) {
        Type *callee_type =
            mir_call_type_from_operand_values(&builder, &clone, clone.type);
        if (!callee_type || mir_type_has_type_vars(callee_type)) {
          callee_type =
              mir_infer_call_type(&builder, &clone, clone.data.call.callee_type);
        }
        if (callee_type && !mir_type_has_type_vars(callee_type)) {
          clone.data.call.callee_type = callee_type;
        }
      }
      if (clone.kind == MIR_CALL && clone.data.call.callee != MIR_NO_VALUE) {
        Type *callee_value_type =
            mir_function_value_type(fn, clone.data.call.callee);
        MirInstr *callee_def =
            mir_function_find_def_instr(fn, clone.data.call.callee);
        // Preserve returned closure boundaries on indirect callbacks.
        if ((!callee_def || callee_def->kind != MIR_FN_REF) &&
            callee_value_type && callee_value_type->kind == T_FN &&
            !mir_type_has_type_vars(callee_value_type)) {
          clone.data.call.callee_type = callee_value_type;
        }
        if (callee_value_type && is_closure(callee_value_type) &&
            !mir_type_has_type_vars(callee_value_type)) {
          Type *callable_type =
              mir_closure_callable_type(fn_arena, callee_value_type);
          MirValueId env =
              mir_closure_get_env(&builder, callee_value_type->closure_meta,
                                  clone.origin, clone.data.call.callee);
          MirValueId closure_fn = mir_closure_fn(
              &builder, callable_type, clone.origin, clone.data.call.callee);
          if (callable_type && env != MIR_NO_VALUE &&
              closure_fn != MIR_NO_VALUE) {
            MirValueIdVec operands = {0};
            MirOperandUseVec operand_uses = {0};
            mir_value_id_vec_push(fn_arena, &operands, env);
            mir_operand_use_vec_push(fn_arena, &operand_uses,
                                     MIR_OPERAND_USE_BORROW);
            for (size_t k = 0; k < clone.data.call.operands.len; k++) {
              mir_value_id_vec_push(fn_arena, &operands,
                                    clone.data.call.operands.items[k]);
              mir_operand_use_vec_push(
                  fn_arena, &operand_uses,
                  k < clone.data.call.operand_uses.len
                      ? clone.data.call.operand_uses.items[k]
                      : MIR_OPERAND_USE_CONSUME);
            }
            clone.data.call.callee = closure_fn;
            clone.data.call.callee_type = callable_type;
            clone.data.call.operands = operands;
            clone.data.call.operand_uses = operand_uses;
          }
        }
      }
      if (clone.kind == MIR_CALL && !clone.data.call.builtin &&
          clone.data.call.builtin_name) {
        clone.data.call.builtin = mir_program_lookup_builtin(
            builder.program, clone.data.call.builtin_name);
        if (!clone.data.call.builtin) {
          mir_builder_error_at(&builder, clone.origin, "unknown builtin `%s`",
                               clone.data.call.builtin_name);
          return NULL;
        }
      }
      if (clone.kind == MIR_CALL && clone.data.call.builtin) {
        Type *callee_type = mir_clone_call_type_from_source_operands(
            program, fn_arena, subst, source, instr, clone.type);
        if (callee_type && !mir_type_has_type_vars(callee_type)) {
          clone.data.call.callee_type = callee_type;
        }
        mir_specialize_call_fn_ref_operands(&builder, &clone);
        result = mir_lower_specialized_builtin_call(&builder, &clone);
      }
      if (clone.kind == MIR_CALL && !clone.data.call.builtin) {
        mir_split_returned_calls(&builder, &clone);
        mir_specialize_call_fn_ref_operands(&builder, &clone);
        clone.data.call.specialized_name =
            mir_call_specialized_name(&builder, &clone);
        MirFunction *specialized =
            mir_materialize_call_specialization(&builder, &clone);
        if (specialized) {
          clone.data.call.specialized_name = specialized->name;
          clone.data.call.specialized_fn = specialized;
        }
        mir_call_apply_callee_summary(&builder, &clone);
      }
      if (clone.kind == MIR_CORO_NEW) {
        mir_specialize_call_fn_ref_operands(&builder, &clone);
        clone.data.call.specialized_name =
            mir_call_specialized_name(&builder, &clone);
        MirFunction *specialized =
            mir_materialize_call_specialization(&builder, &clone);
        if (specialized) {
          clone.data.call.specialized_name = specialized->name;
          clone.data.call.specialized_fn = specialized;
        }
        mir_call_apply_callee_summary(&builder, &clone);
      }
      if (result == MIR_NO_VALUE) {
        result = mir_builder_append_instr(&builder, clone);
      }
      if (instr->result < value_map_len) {
        value_map[instr->result] = result;
      }
    }

    switch (source_block->term.kind) {
    case MIR_TERM_NONE:
      block->term = (MirTerminator){.kind = MIR_TERM_NONE,
                                    .value = MIR_NO_VALUE,
                                    .cond = MIR_NO_VALUE,
                                    .target = MIR_NO_BLOCK,
                                    .then_block = MIR_NO_BLOCK,
                                    .else_block = MIR_NO_BLOCK};
      break;
    case MIR_TERM_RETURN:
      block->term =
          (MirTerminator){.kind = MIR_TERM_RETURN,
                          .value = mir_remap_value(value_map, value_map_len,
                                                   source_block->term.value),
                          .cond = MIR_NO_VALUE,
                          .target = MIR_NO_BLOCK,
                          .then_block = MIR_NO_BLOCK,
                          .else_block = MIR_NO_BLOCK};
      break;
    case MIR_TERM_BR:
      block->term = (MirTerminator){.kind = MIR_TERM_BR,
                                    .value = MIR_NO_VALUE,
                                    .cond = MIR_NO_VALUE,
                                    .target = source_block->term.target,
                                    .then_block = MIR_NO_BLOCK,
                                    .else_block = MIR_NO_BLOCK};
      break;
    case MIR_TERM_COND:
      block->term =
          (MirTerminator){.kind = MIR_TERM_COND,
                          .value = MIR_NO_VALUE,
                          .cond = mir_remap_value(value_map, value_map_len,
                                                  source_block->term.cond),
                          .target = MIR_NO_BLOCK,
                          .then_block = source_block->term.then_block,
                          .else_block = source_block->term.else_block};
      break;
    case MIR_TERM_YIELD:
      block->term =
          (MirTerminator){.kind = MIR_TERM_YIELD,
                          .value = mir_remap_value(value_map, value_map_len,
                                                   source_block->term.value),
                          .cond = MIR_NO_VALUE,
                          .target = source_block->term.target,
                          .then_block = MIR_NO_BLOCK,
                          .else_block = MIR_NO_BLOCK};
      break;
    case MIR_TERM_CORO_RESTART: {
      MirValueIdVec args = {0};
      for (size_t k = 0; k < source_block->term.args.len; k++) {
        mir_value_id_vec_push(
            program->arena, &args,
            mir_remap_value(value_map, value_map_len,
                            source_block->term.args.items[k]));
      }
      block->term = (MirTerminator){.kind = MIR_TERM_CORO_RESTART,
                                    .value = MIR_NO_VALUE,
                                    .cond = MIR_NO_VALUE,
                                    .target = source_block->term.target,
                                    .then_block = MIR_NO_BLOCK,
                                    .else_block = MIR_NO_BLOCK,
                                    .args = args};
      break;
    }
    case MIR_TERM_CORO_DONE:
      block->term = (MirTerminator){.kind = MIR_TERM_CORO_DONE,
                                    .value = MIR_NO_VALUE,
                                    .cond = MIR_NO_VALUE,
                                    .target = MIR_NO_BLOCK,
                                    .then_block = MIR_NO_BLOCK,
                                    .else_block = MIR_NO_BLOCK};
      break;
    case MIR_TERM_TAIL_CALL: {
      MirValueIdVec args = {0};
      for (size_t k = 0; k < source_block->term.args.len; k++) {
        mir_value_id_vec_push(
            program->arena, &args,
            mir_remap_value(value_map, value_map_len,
                            source_block->term.args.items[k]));
      }
      block->term =
          (MirTerminator){.kind = MIR_TERM_TAIL_CALL,
                          .value = mir_remap_value(value_map, value_map_len,
                                                   source_block->term.value),
                          .cond = MIR_NO_VALUE,
                          .target = MIR_NO_BLOCK,
                          .then_block = MIR_NO_BLOCK,
                          .else_block = MIR_NO_BLOCK,
                          .args = args};
      break;
    }
    case MIR_TERM_UNREACHABLE:
      block->term = (MirTerminator){.kind = MIR_TERM_UNREACHABLE,
                                    .value = MIR_NO_VALUE,
                                    .cond = MIR_NO_VALUE,
                                    .target = MIR_NO_BLOCK,
                                    .then_block = MIR_NO_BLOCK,
                                    .else_block = MIR_NO_BLOCK};
      break;
    }
  }

  mir_remap_deferred_phi_incomings(fn, value_map, value_map_len);
  if (!mir_relocate_clone_values(fn, reserved, value_map, value_map_len)) {
    return NULL;
  }
  mir_resolve_named_extract_fields(fn);
  return fn;
}

static MirFunction *mir_materialize_call_specialization(MirBuilder *builder,
                                                        MirInstr *call) {
  if (!builder || !builder->program || !call ||
      !call->data.call.specialized_name) {
    return NULL;
  }

  MirInstr *callee_def = mir_call_callee_fn_ref(builder, call);
  if (!callee_def) {
    return NULL;
  }

  MirFunction *source = callee_def->data.fn_ref.fn;
  if (!source) {
    return NULL;
  }
  if (!mir_type_has_type_vars(source->type)) {
    return NULL;
  }

  MirFunction *existing = mir_program_find_specialization(
      builder->program, source, call->data.call.callee_type,
      call->data.call.specialized_name);
  if (existing) {
    return existing;
  }

  return mir_clone_specialized_function(builder->program, source,
                                        call->data.call.specialized_name,
                                        call->data.call.callee_type, call->origin);
}

static Type *mir_application_expected_callee_type(MirArena *arena, Ast *ast,
                                                  Type *function_type) {
  if (!arena || !ast || ast->tag != AST_APPLICATION) {
    return NULL;
  }

  FnAttributes *attrs = NULL;
  if (ast->data.AST_APPLICATION.len > 0) {
    attrs = mir_arena_alloc(
        arena, sizeof(FnAttributes) * ast->data.AST_APPLICATION.len,
        MIR_ALIGNOF(FnAttributes));
    Type *cursor = function_type;
    for (size_t i = 0; i < ast->data.AST_APPLICATION.len; i++) {
      attrs[i] =
          cursor && cursor->kind == T_FN ? cursor->data.T_FN.attributes : 0;
      cursor = cursor && cursor->kind == T_FN ? cursor->data.T_FN.to : NULL;
    }
  }

  Type *type = ast->type;
  for (size_t i = ast->data.AST_APPLICATION.len; i > 0; i--) {
    Ast *arg = ast->data.AST_APPLICATION.args + (i - 1);
    Type *fn_type = mir_arena_alloc(arena, sizeof(Type), MIR_ALIGNOF(Type));
    if (!fn_type) {
      return NULL;
    }
    memset(fn_type, 0, sizeof(*fn_type));
    fn_type->kind = T_FN;
    fn_type->data.T_FN.from = arg->type;
    fn_type->data.T_FN.to = type;
    fn_type->data.T_FN.attributes = attrs ? attrs[i - 1] : 0;
    type = fn_type;
  }
  return type;
}

static void mir_call_push_operand(MirArena *arena, MirInstr *call,
                                  MirValueId operand, MirOperandUse use) {
  if (!arena || !call || !mir_instr_is_call_like(call) ||
      operand == MIR_NO_VALUE) {
    return;
  }
  mir_value_id_vec_push(arena, &call->data.call.operands, operand);
  mir_operand_use_vec_push(arena, &call->data.call.operand_uses, use);
}

static MirFunction *mir_call_summary_function(MirBuilder *builder,
                                              MirInstr *call) {
  if (!builder || !builder->program || !builder->fn || !call ||
      !mir_instr_is_call_like(call) || call->data.call.builtin) {
    return NULL;
  }

  if (call->data.call.specialized_fn) {
    return call->data.call.specialized_fn;
  }

  MirInstr *callee =
      mir_function_find_def_instr(builder->fn, call->data.call.callee);
  if (!callee || callee->kind != MIR_FN_REF || !callee->data.fn_ref.fn) {
    return NULL;
  }

  return callee->data.fn_ref.fn;
}

static const MirFnSummary *mir_call_summary(MirBuilder *builder,
                                            MirInstr *call) {
  if (!mir_instr_is_call_like(call)) {
    return NULL;
  }

  if (call->data.call.builtin) {
    return &call->data.call.builtin->summary;
  }

  MirFunction *callee = mir_call_summary_function(builder, call);
  if (callee) {
    return &callee->summary;
  }

  return builder && builder->fn
             ? mir_value_callable_summary(builder->fn, call->data.call.callee)
             : NULL;
}

static void mir_call_apply_callee_summary(MirBuilder *builder, MirInstr *call) {
  const MirFnSummary *summary = mir_call_summary(builder, call);
  if (!builder || !builder->program || !call || !summary) {
    return;
  }

  while (call->data.call.operand_uses.len < call->data.call.operands.len) {
    mir_operand_use_vec_push(builder->program->arena,
                             &call->data.call.operand_uses,
                             MIR_OPERAND_USE_CONSUME);
  }

  size_t len = call->data.call.operands.len;
  if (summary->param_uses.len < len) {
    len = summary->param_uses.len;
  }
  for (size_t i = 0; i < len; i++) {
    call->data.call.operand_uses.items[i] = summary->param_uses.items[i];
  }
}

static bool mir_call_push_application_args(MirBuilder *builder, MirInstr *call,
                                           Ast *ast, MirCtx *ctx,
                                           MirArena *arena,
                                           Type *function_type) {
  if (mir_application_is_void_call(ast, function_type) ||
      mir_application_is_void_call(ast,
                                   call ? call->data.call.callee_type : NULL)) {
    return true;
  }

  Type *param = function_type;
  Type *expected =
      param && !is_closure(param) ? call->data.call.callee_type : NULL;
  for (size_t i = 0; i < ast->data.AST_APPLICATION.len; i++) {
    Ast *arg_ast = ast->data.AST_APPLICATION.args + i;
    MirValueId arg = mir_expr(builder, arg_ast, ctx);
    if (arg == MIR_NO_VALUE) {
      return false;
    }

    if (param && param->kind == T_FN) {
      MirValueId original = arg;
      arg = mir_from_value(builder, arg_ast, arg, arg_ast->type,
                           param->data.T_FN.from);
      if (arg == MIR_NO_VALUE) {
        return false;
      }
      // Specialize direct calls on the converted operand.
      if (expected && expected->kind == T_FN) {
        if (arg != original) {
          expected->data.T_FN.from = param->data.T_FN.from;
        }
        expected = expected->data.T_FN.to;
      }
      param = param->data.T_FN.to;
    }

    mir_call_push_operand(arena, call, arg, MIR_OPERAND_USE_CONSUME);
  }
  return true;
}

static bool mir_application_is_partial(Ast *ast) {
  if (!ast || ast->tag != AST_APPLICATION ||
      !ast->data.AST_APPLICATION.function ||
      !ast->data.AST_APPLICATION.function->type) {
    return false;
  }
  return application_is_partial(ast);
}

static Ast *mir_application_root_function(Ast *app) {
  Ast *fn = app;
  while (fn && fn->tag == AST_APPLICATION) {
    fn = fn->data.AST_APPLICATION.function;
  }
  return fn;
}

static size_t mir_application_flat_arg_count(Ast *app) {
  if (!app || app->tag != AST_APPLICATION) {
    return 0;
  }

  size_t count = app->data.AST_APPLICATION.len;
  Ast *fn = app->data.AST_APPLICATION.function;
  if (fn && fn->tag == AST_APPLICATION) {
    count += mir_application_flat_arg_count(fn);
  }
  return count;
}

static size_t mir_application_collect_flat_args(Ast *app, Ast *args,
                                                size_t offset) {
  if (!app || app->tag != AST_APPLICATION) {
    return offset;
  }

  Ast *fn = app->data.AST_APPLICATION.function;
  if (fn && fn->tag == AST_APPLICATION) {
    offset = mir_application_collect_flat_args(fn, args, offset);
  }

  for (size_t i = 0; i < app->data.AST_APPLICATION.len; i++) {
    args[offset++] = app->data.AST_APPLICATION.args[i];
  }
  return offset;
}

static Ast *mir_application_flatten_if_saturated(MirArena *arena, Ast *app) {
  if (!arena || !app || app->tag != AST_APPLICATION ||
      !app->data.AST_APPLICATION.function ||
      app->data.AST_APPLICATION.function->tag != AST_APPLICATION) {
    return app;
  }

  Ast *nested = app->data.AST_APPLICATION.function;
  Ast *nested_root = mir_application_root_function(nested);
  if (nested_root && nested_root->tag == AST_IDENTIFIER &&
      strcmp(nested_root->data.AST_IDENTIFIER.value, "array_at") == 0 &&
      nested->data.AST_APPLICATION.len == 2) {
    return app;
  }

  Ast *root = mir_application_root_function(app);
  if (!root || !root->type || root->type->kind != T_FN) {
    return app;
  }

  size_t arg_count = mir_application_flat_arg_count(app);
  int expected = fn_type_args_len(root->type);
  if (expected <= 0 || arg_count > (size_t)expected) {
    return app;
  }

  Ast *flat = mir_arena_alloc(arena, sizeof(Ast), MIR_ALIGNOF(Ast));
  Ast *args = arg_count ? mir_arena_alloc(arena, sizeof(Ast) * arg_count,
                                          MIR_ALIGNOF(Ast))
                        : NULL;
  if (!flat || (arg_count && !args)) {
    return app;
  }

  *flat = *app;
  flat->data.AST_APPLICATION.function = root;
  flat->data.AST_APPLICATION.args = args;
  flat->data.AST_APPLICATION.len = arg_count;
  mir_application_collect_flat_args(app, args, 0);
  return flat;
}

static size_t mir_fn_param_count(Type *type) {
  size_t count = 0;
  for (Type *cursor = type; cursor && cursor->kind == T_FN;
       cursor = cursor->data.T_FN.to) {
    count++;
  }
  return count;
}

static Type *mir_fn_type_from_args(MirArena *arena, Type **args, size_t len,
                                   Type *result_type) {
  if (!arena) {
    return result_type;
  }

  Type *type = result_type;
  for (size_t i = len; i > 0; i--) {
    Type *fn_type = mir_arena_alloc(arena, sizeof(Type), MIR_ALIGNOF(Type));
    if (!fn_type) {
      return result_type;
    }
    memset(fn_type, 0, sizeof(*fn_type));
    fn_type->kind = T_FN;
    fn_type->data.T_FN.from = args[i - 1];
    fn_type->data.T_FN.to = type;
    type = fn_type;
  }
  return type;
}

static const char *mir_builtin_function_name(MirProgram *program,
                                             MirBuiltinSymbol *builtin) {
  if (!program || !program->arena || !builtin || !builtin->name) {
    return NULL;
  }

  const char *op_name = NULL;
  if (strcmp(builtin->name, "+") == 0) {
    op_name = "op_add";
  } else if (strcmp(builtin->name, "-") == 0) {
    op_name = "op_sub";
  } else if (strcmp(builtin->name, "*") == 0) {
    op_name = "op_mul";
  } else if (strcmp(builtin->name, "/") == 0) {
    op_name = "op_div";
  } else if (strcmp(builtin->name, "%") == 0) {
    op_name = "op_mod";
  } else if (strcmp(builtin->name, "==") == 0) {
    op_name = "op_eq";
  } else if (strcmp(builtin->name, "!=") == 0) {
    op_name = "op_neq";
  } else if (strcmp(builtin->name, "<") == 0) {
    op_name = "op_lt";
  } else if (strcmp(builtin->name, "<=") == 0) {
    op_name = "op_lte";
  } else if (strcmp(builtin->name, ">") == 0) {
    op_name = "op_gt";
  } else if (strcmp(builtin->name, ">=") == 0) {
    op_name = "op_gte";
  } else if (strcmp(builtin->name, "&&") == 0) {
    op_name = "op_and";
  } else if (strcmp(builtin->name, "||") == 0) {
    op_name = "op_or";
  } else if (strcmp(builtin->name, "!") == 0) {
    op_name = "op_not";
  } else if (strcmp(builtin->name, "::") == 0) {
    op_name = "op_list_prepend";
  }

  const char *name =
      op_name ? mir_arena_strdup(program->arena, op_name)
              : mir_symbol_sanitize(program->arena, builtin->name, "builtin");
  return name ? mir_arena_printf(program->arena, "$builtin.%s", name) : NULL;
}

static MirFunction *mir_materialize_builtin_function(MirProgram *program,
                                                     MirBuiltinSymbol *builtin,
                                                     Ast *origin) {
  if (!program || !program->arena || !builtin || !builtin->type ||
      builtin->type->kind != T_FN) {
    return NULL;
  }

  if (builtin->function != MIR_NO_FUNCTION) {
    MirFunction *existing =
        mir_program_get_function(program, builtin->function);
    if (existing && existing->id >= program->imported_functions) {
      return existing;
    }
    builtin->function = MIR_NO_FUNCTION;
  }

  const char *name = mir_builtin_function_name(program, builtin);
  if (!name) {
    return NULL;
  }

  // Imported builtin wrappers are private to their native object.
  for (size_t i = program->imported_functions; i < program->functions.len; i++) {
    MirFunction *existing = program->functions.items[i];
    if (CHARS_EQ(existing->name, name)) {
      builtin->function = existing->id;
      return existing;
    }
  }

  MirFunction *fn =
      mir_program_add_function(program, name, builtin->type, origin);
  MirBlock *entry = fn ? mir_function_add_block(fn, "entry") : NULL;
  if (!fn || !entry) {
    return NULL;
  }
  fn->summary.result = builtin->summary.result;
  builtin->function = fn->id;

  MirBuilder builder;
  mir_builder_init(&builder, program, fn);
  mir_builder_position_at_end(&builder, entry);

  MirInstr call =
      mir_make_instr(MIR_CALL, fn_return_type(builtin->type), origin);
  mir_emit_call_init(&call, MIR_NO_VALUE, builtin, builtin->type);

  size_t index = 0;
  for (Type *cursor = builtin->type; cursor && cursor->kind == T_FN;
       cursor = cursor->data.T_FN.to, index++) {
    Type *param_type = cursor->data.T_FN.from;
    MirValueId param = mir_function_add_param(
        fn, mir_arena_printf(program->arena, "arg%zu", index), param_type,
        origin);
    if (param == MIR_NO_VALUE) {
      mir_builder_set_unreachable_if_open(&builder);
      return fn;
    }
    if (index < builtin->summary.param_uses.len) {
      mir_function_set_param_use(fn, index,
                                 builtin->summary.param_uses.items[index]);
    }
    mir_call_push_operand(program->arena, &call, param,
                          mir_function_param_use(fn, index));
  }

  mir_call_apply_callee_summary(&builder, &call);
  MirValueId result = mir_builder_append_instr(&builder, call);
  if (result == MIR_NO_VALUE) {
    mir_builder_set_unreachable_if_open(&builder);
    return fn;
  }
  mir_builder_set_return(&builder, result);
  return fn;
}

static MirFunction *mir_direct_callee_function(MirBuilder *builder,
                                               Ast *function, MirCtx *ctx) {
  if (!builder || !builder->program || !function) {
    return NULL;
  }

  if (function->tag == AST_IDENTIFIER) {
    MirValueId value = MIR_NO_VALUE;
    if (mir_ctx_lookup_value(ctx, function->data.AST_IDENTIFIER.value,
                             &value)) {
      MirInstr *def = mir_function_find_def_instr(builder->fn, value);
      if (def && def->kind == MIR_FN_REF) {
        return def->data.fn_ref.fn;
      }
    }

    MirSymbol *symbol = mir_resolve_ast_symbol(builder, function, ctx);
    if (symbol && (symbol->kind == MIR_SYMBOL_FUNCTION ||
                   symbol->kind == MIR_SYMBOL_EXTERN_FUNCTION)) {
      return symbol->as.function;
    }

    MirBuiltinSymbol *builtin = mir_program_lookup_builtin(
        builder->program, function->data.AST_IDENTIFIER.value);
    if (builtin) {
      return mir_materialize_builtin_function(builder->program, builtin,
                                              function);
    }

    MirFunction *scoped = mir_program_find_scoped_function(
        builder->program, builder->fn, function->data.AST_IDENTIFIER.value);
    if (scoped) {
      return scoped;
    }

    return mir_program_find_function_by_name(
        builder->program, function->data.AST_IDENTIFIER.value);
  }

  if (function->tag == AST_RECORD_ACCESS) {
    MirSymbol *symbol = mir_resolve_ast_symbol(builder, function, ctx);
    if (symbol && (symbol->kind == MIR_SYMBOL_FUNCTION ||
                   symbol->kind == MIR_SYMBOL_EXTERN_FUNCTION)) {
      return symbol->as.function;
    }
  }

  return NULL;
}

static const char *mir_curried_wrapper_name(MirArena *arena,
                                            MirFunction *callee,
                                            bool captures_env) {
  static unsigned counter = 0;
  const char *callee_name = callee && callee->name ? callee->name : "callable";
  return mir_arena_printf(arena, "%s.curried.%s.%u",
                          captures_env ? "closure" : "const", callee_name,
                          counter++);
}

static MirValueId
mir_append_curried_inner_call(MirBuilder *wrapper_builder, Ast *origin,
                              MirFunction *callee, Type *callee_type,
                              MirValueIdVec operands, Type **operand_types,
                              size_t operand_count, Type *result_type) {

  MirValueId callee_ref =
      mir_fn_ref(wrapper_builder, callee_type, origin, callee);
  if (callee_ref == MIR_NO_VALUE) {
    return MIR_NO_VALUE;
  }

  MirInstr call = mir_make_instr(MIR_CALL, result_type, origin);
  call.data.call.operands = operands;
  call.data.call.operand_uses = (MirOperandUseVec){0};
  for (size_t i = 0; i < operands.len; i++) {
    mir_operand_use_vec_push(wrapper_builder->fn->arena,
                             &call.data.call.operand_uses,
                             MIR_OPERAND_USE_CONSUME);
  }
  mir_emit_call_init(&call, callee_ref, NULL,
                     mir_fn_type_from_args(wrapper_builder->fn->arena,
                                           operand_types, operand_count,
                                           result_type));
  mir_specialize_call_fn_ref_operands(wrapper_builder, &call);
  call.data.call.specialized_name =
      mir_call_specialized_name(wrapper_builder, &call);

  MirFunction *specialized =
      mir_materialize_call_specialization(wrapper_builder, &call);
  if (specialized) {
    call.data.call.specialized_name = specialized->name;
    call.data.call.specialized_fn = specialized;
  }
  mir_call_apply_callee_summary(wrapper_builder, &call);

  return mir_builder_append_instr(wrapper_builder, call);
}

static Type *mir_call_type_from_operand_values(MirBuilder *builder,
                                               MirInstr *call,
                                               Type *result_type) {
  if (!builder || !builder->program || !builder->fn || !call) {
    return NULL;
  }

  size_t operand_count = call->data.call.operands.len;
  Type **operand_types =
      operand_count
          ? mir_arena_alloc(builder->program->arena,
                            sizeof(Type *) * operand_count, MIR_ALIGNOF(Type *))
          : NULL;
  if (operand_count && !operand_types) {
    return NULL;
  }

  for (size_t i = 0; i < operand_count; i++) {
    operand_types[i] =
        mir_function_value_type(builder->fn, call->data.call.operands.items[i]);
    if (!operand_types[i]) {
      return NULL;
    }
  }

  Type *type = mir_fn_type_from_args(builder->fn->arena, operand_types,
                                     operand_count, result_type);
  Type *expected = call->data.call.callee_type;
  for (Type *cursor = type;
       cursor && cursor->kind == T_FN && expected && expected->kind == T_FN;
       cursor = cursor->data.T_FN.to, expected = expected->data.T_FN.to) {
    cursor->data.T_FN.attributes = expected->data.T_FN.attributes;
  }
  return type;
}

static Type *mir_infer_call_type(MirBuilder *builder, MirInstr *call,
                                 Type *signature) {
  if (!builder || !builder->program || !builder->fn || !call ||
      !signature || !mir_type_has_type_vars(signature)) {
    return NULL;
  }

  MirTypeSubst *subst = NULL;
  Type *cursor = signature;
  for (size_t i = 0;
       i < call->data.call.operands.len && cursor && cursor->kind == T_FN;
       i++, cursor = cursor->data.T_FN.to) {
    Type *actual =
        mir_function_value_type(builder->fn, call->data.call.operands.items[i]);
    Type *expected = cursor->data.T_FN.from;
    if (actual && expected && !mir_type_has_type_vars(actual) &&
        !mir_collect_type_subst(builder->program->arena, &subst, expected,
                                actual)) {
      return NULL;
    }
  }

  Type *type = mir_substitute_type(builder->fn->arena, subst, signature);
  return type && !mir_type_has_type_vars(type) ? type : NULL;
}

// A constructor can lower to a pointer even when its AST describes a sample.
static void mir_refine_generic_call(MirBuilder *builder, MirInstr *call,
                                    MirFunction *target) {
  if (!target || !mir_type_has_type_vars(target->type)) {
    return;
  }

  Type *expected = call->data.call.callee_type;
  for (size_t i = 0; i < call->data.call.operands.len; i++) {
    if (!expected || expected->kind != T_FN) {
      return;
    }
    Type *actual =
        mir_function_value_type(builder->fn, call->data.call.operands.items[i]);
    Type *param = expected->data.T_FN.from;
    expected = expected->data.T_FN.to;
    if (!actual || !is_pointer_type(actual) || !param || param->kind != T_NUM) {
      continue;
    }

    Type *signature = mir_infer_call_type(builder, call, target->type);
    Type *result = signature;
    for (size_t j = 0; j < call->data.call.operands.len; j++) {
      if (!result || result->kind != T_FN) {
        return;
      }
      result = result->data.T_FN.to;
    }
    call->data.call.callee_type = signature;
    mir_function_set_value_type(builder->fn, call->data.call.callee, signature);
    call->type = result;
    return;
  }
}

static void mir_update_call_result_type(MirBuilder *builder, MirInstr *call,
                                        Type *result_type) {
  if (!builder || !builder->fn || !call || !mir_instr_is_call_like(call) ||
      !result_type) {
    return;
  }

  call->type = result_type;
  mir_function_set_value_type(builder->fn, call->result, result_type);
  call->data.call.callee_type =
      mir_call_type_from_operand_values(builder, call, result_type);
  mir_specialize_call_fn_ref_operands(builder, call);

  if (call->data.call.builtin) {
    return;
  }

  call->data.call.specialized_name = mir_call_specialized_name(builder, call);
  call->data.call.specialized_fn = NULL;
  MirFunction *specialized = mir_materialize_call_specialization(builder, call);
  if (specialized) {
    call->data.call.specialized_name = specialized->name;
    call->data.call.specialized_fn = specialized;
  }
}

static void mir_update_closure_value_type(MirBuilder *builder,
                                          MirInstr *closure, Type *type) {
  if (!builder || !builder->program || !builder->fn || !closure ||
      closure->kind != MIR_CONSTRUCT ||
      closure->data.construct.kind != MIR_CONSTRUCT_CLOSURE || !type ||
      !is_closure(type) || !type->closure_meta) {
    return;
  }

  closure->type = type;
  mir_function_set_value_type(builder->fn, closure->result, type);

  MirInstr *env = mir_function_find_def_instr(
      builder->fn, closure->data.construct.operands[1]);
  if (env && env->kind == MIR_CONSTRUCT &&
      env->data.construct.kind == MIR_CONSTRUCT_CLOSURE_ENV) {
    env->type = type->closure_meta;
    mir_function_set_value_type(builder->fn, env->result, type->closure_meta);
  }

  MirInstr *fn_ref = mir_function_find_def_instr(
      builder->fn, closure->data.construct.operands[0]);
  if (!fn_ref || fn_ref->kind != MIR_FN_REF) {
    return;
  }

  Type *impl_type = NULL;
  MirFunction *impl = mir_specialize_closure_impl_fn_ref(
      builder->program, builder->fn->arena, fn_ref, type, &impl_type);
  if (!impl_type || mir_type_has_type_vars(impl_type)) {
    return;
  }
  fn_ref->type = impl_type;
  mir_function_set_value_type(builder->fn, fn_ref->result, impl_type);

  if (impl) {
    closure->data.construct.impl_fn = impl->id;
    closure->data.construct.impl_name = impl->name;
    mir_function_set_value_callable_summary(builder->fn, fn_ref->result,
                                            &impl->summary);
    mir_function_set_value_callable_summary(builder->fn, closure->result,
                                            &impl->summary);
  }
}

void mir_prepare_call(MirBuilder *builder, MirInstr *call) {
  if (!builder || !call || !mir_instr_is_call_like(call)) {
    return;
  }

  mir_specialize_call_fn_ref_operands(builder, call);
  if (!call->data.call.builtin) {
    call->data.call.specialized_name = mir_call_specialized_name(builder, call);
    call->data.call.specialized_fn = NULL;
    MirFunction *specialized =
        mir_materialize_call_specialization(builder, call);
    if (specialized) {
      call->data.call.specialized_name = specialized->name;
      call->data.call.specialized_fn = specialized;
    }
  }
  mir_call_apply_callee_summary(builder, call);
}

MirValueId mir_call_value(MirBuilder *builder, Type *type, Ast *origin,
                          MirValueId callee, Type *callee_type,
                          const MirValueId *args, size_t argc) {
  if (!builder || !builder->program || !builder->fn || callee == MIR_NO_VALUE ||
      !callee_type || callee_type->kind != T_FN || (argc > 0 && !args)) {
    return MIR_NO_VALUE;
  }

  MirInstr call = mir_make_instr(MIR_CALL, type, origin);
  MirArena *arena = builder->fn->arena;
  mir_emit_call_init(&call, callee, NULL, callee_type);

  if (is_closure(callee_type) && callee_type->closure_meta) {
    MirInstr *callee_def = mir_function_find_def_instr(builder->fn, callee);
    if (callee_def && callee_def->kind == MIR_CALL &&
        callee_def->type != callee_type) {
      mir_update_call_result_type(builder, callee_def, callee_type);
    } else if (callee_def && callee_def->kind == MIR_CONSTRUCT &&
               callee_def->data.construct.kind == MIR_CONSTRUCT_CLOSURE &&
               callee_def->type != callee_type) {
      mir_update_closure_value_type(builder, callee_def, callee_type);
    }

    MirValueId env =
        mir_closure_get_env(builder, callee_type->closure_meta, origin, callee);
    Type *callable_type = mir_closure_callable_type(arena, callee_type);
    MirValueId fn = mir_closure_fn(builder, callable_type, origin, callee);
    if (env == MIR_NO_VALUE || fn == MIR_NO_VALUE) {
      return MIR_NO_VALUE;
    }

    call.data.call.callee = fn;
    call.data.call.callee_type = callable_type;
    mir_call_push_operand(arena, &call, env, MIR_OPERAND_USE_BORROW);
  }

  for (size_t i = 0; i < argc; i++) {
    if (args[i] == MIR_NO_VALUE) {
      return MIR_NO_VALUE;
    }
    mir_call_push_operand(arena, &call, args[i], MIR_OPERAND_USE_CONSUME);
  }

  mir_prepare_call(builder, &call);
  return mir_builder_append_instr(builder, call);
}

static MirFunction *mir_build_const_curried_wrapper(MirBuilder *builder,
                                                    Ast *app, MirCtx *ctx,
                                                    MirFunction *callee) {
  if (!builder || !builder->program || !app || app->tag != AST_APPLICATION ||
      !callee || !app->type) {
    return NULL;
  }

  MirArena *arena = builder->fn->arena;
  const char *name = mir_curried_wrapper_name(arena, callee, false);
  MirFunction *wrapper =
      mir_program_add_function_arena(builder->program, name, app->type, app, arena);
  MirBlock *entry = wrapper ? mir_function_add_block(wrapper, "entry") : NULL;
  if (!wrapper || !entry) {
    return NULL;
  }

  MirBuilder wrapper_builder;
  mir_builder_init(&wrapper_builder, builder->program, wrapper);
  mir_builder_position_at_end(&wrapper_builder, entry);

  MirCtx wrapper_ctx = {
      .env = ctx ? ctx->env : builder->program->type_env,
      .frame = NULL,
      .current_module =
          ctx ? ctx->current_module : builder->program->root_module,
      .export_bindings = false,
  };
  ht table;
  MirStackFrame frame;
  mir_stack_frame_init(arena, &table, &frame, NULL);
  wrapper_ctx.frame = &frame;

  size_t captured_count = app->data.AST_APPLICATION.len;
  size_t remaining_count = mir_fn_param_count(app->type);
  size_t operand_count = captured_count + remaining_count;
  Type **operand_types =
      operand_count ? mir_arena_alloc(arena, sizeof(Type *) * operand_count,
                                      MIR_ALIGNOF(Type *))
                    : NULL;
  if (operand_count && !operand_types) {
    return NULL;
  }

  MirValueIdVec operands = {0};
  for (size_t i = 0; i < captured_count; i++) {
    Ast *arg = app->data.AST_APPLICATION.args + i;
    MirValueId value = mir_expr(&wrapper_builder, arg, &wrapper_ctx);
    if (value == MIR_NO_VALUE) {
      mir_builder_set_unreachable_if_open(&wrapper_builder);
      return wrapper;
    }
    operand_types[i] = arg->type;
    mir_value_id_vec_push(arena, &operands, value);
  }

  Type *cursor = app->type;
  for (size_t i = 0; i < remaining_count && cursor && cursor->kind == T_FN;
       i++, cursor = cursor->data.T_FN.to) {
    Type *param_type = cursor->data.T_FN.from;
    MirValueId param = mir_function_add_param(
        wrapper, mir_arena_printf(arena, "arg%zu", i), param_type, app);
    operand_types[captured_count + i] = param_type;
    mir_value_id_vec_push(arena, &operands, param);
  }

  Type *result_type = cursor ? cursor : fn_return_type(app->type);
  MirValueId result = mir_append_curried_inner_call(
      &wrapper_builder, app, callee, app->data.AST_APPLICATION.function->type,
      operands, operand_types, operand_count, result_type);
  if (result != MIR_NO_VALUE) {
    mir_builder_set_return(&wrapper_builder, result);
  } else {
    mir_builder_set_unreachable_if_open(&wrapper_builder);
  }

  return wrapper;
}

static MirFunction *mir_build_env_curried_wrapper(MirBuilder *builder, Ast *app,
                                                  MirCtx *ctx,
                                                  MirFunction *callee,
                                                  Type *impl_type) {
  if (!builder || !builder->program || !app || app->tag != AST_APPLICATION ||
      !callee || !app->type || !app->type->closure_meta || !impl_type) {
    return NULL;
  }

  MirArena *arena = builder->fn->arena;
  const char *name = mir_curried_wrapper_name(arena, callee, true);
  MirFunction *wrapper =
      mir_program_add_function_arena(builder->program, name, impl_type, app, arena);
  MirBlock *entry = wrapper ? mir_function_add_block(wrapper, "entry") : NULL;
  if (!wrapper || !entry) {
    return NULL;
  }

  MirBuilder wrapper_builder;
  mir_builder_init(&wrapper_builder, builder->program, wrapper);
  mir_builder_position_at_end(&wrapper_builder, entry);

  MirCtx wrapper_ctx = {
      .env = ctx ? ctx->env : builder->program->type_env,
      .frame = NULL,
      .current_module =
          ctx ? ctx->current_module : builder->program->root_module,
      .export_bindings = false,
  };
  ht table;
  MirStackFrame frame;
  mir_stack_frame_init(arena, &table, &frame, NULL);
  wrapper_ctx.frame = &frame;

  Type *env_type = app->type->closure_meta;
  MirValueId env_param = mir_function_add_param(wrapper, "$env", env_type, app);
  if (env_param == MIR_NO_VALUE) {
    return wrapper;
  }

  Type *remaining_type = impl_type && impl_type->kind == T_FN
                             ? impl_type->data.T_FN.to
                             : app->type;
  size_t captured_count = app->data.AST_APPLICATION.len;
  size_t remaining_count = mir_fn_param_count(remaining_type);
  size_t operand_count = captured_count + remaining_count;
  Type **operand_types =
      operand_count ? mir_arena_alloc(arena, sizeof(Type *) * operand_count,
                                      MIR_ALIGNOF(Type *))
                    : NULL;
  if (operand_count && !operand_types) {
    return NULL;
  }

  MirValueIdVec operands = {0};
  for (size_t i = 0; i < captured_count; i++) {
    Type *field_type = NULL;
    if (env_type->kind == T_CONS && env_type->data.T_CONS.args &&
        i < (size_t)env_type->data.T_CONS.num_args) {
      field_type = env_type->data.T_CONS.args[i];
    }
    if (!field_type) {
      field_type = app->data.AST_APPLICATION.args[i].type;
    }

    MirValueId captured = mir_extract_field(&wrapper_builder, field_type,
                                            app->data.AST_APPLICATION.args + i,
                                            env_param, i, NULL);
    if (captured == MIR_NO_VALUE) {
      mir_builder_set_unreachable_if_open(&wrapper_builder);
      return wrapper;
    }
    operand_types[i] = field_type;
    mir_value_id_vec_push(arena, &operands, captured);
  }

  Type *cursor = remaining_type;
  for (size_t i = 0; i < remaining_count && cursor && cursor->kind == T_FN;
       i++, cursor = cursor->data.T_FN.to) {
    Type *param_type = cursor->data.T_FN.from;
    MirValueId param = mir_function_add_param(
        wrapper, mir_arena_printf(arena, "arg%zu", i), param_type, app);
    operand_types[captured_count + i] = param_type;
    mir_value_id_vec_push(arena, &operands, param);
  }

  Type *result_type = cursor ? cursor : fn_return_type(remaining_type);
  MirValueId result = mir_append_curried_inner_call(
      &wrapper_builder, app, callee, app->data.AST_APPLICATION.function->type,
      operands, operand_types, operand_count, result_type);
  if (result != MIR_NO_VALUE) {
    mir_builder_set_return(&wrapper_builder, result);
  } else {
    mir_builder_set_unreachable_if_open(&wrapper_builder);
  }

  return wrapper;
}

static MirValueId mir_partial_application(MirBuilder *builder, Type *type,
                                          Ast *app, MirCtx *ctx) {
  if (!builder || !builder->program || !app || app->tag != AST_APPLICATION) {
    return MIR_NO_VALUE;
  }

  MirFunction *callee = mir_direct_callee_function(
      builder, app->data.AST_APPLICATION.function, ctx);
  if (!callee) {
    fprintf(stderr, "MIR lowering only supports partial application of direct "
                    "functions for now\n");
    print_ast_err(app);
    return MIR_NO_VALUE;
  }

  MirArena *arena = builder->fn->arena;
  if (app->data.AST_APPLICATION.is_curried_with_constants && type &&
      type->kind == T_FN && !is_closure(type)) {
    MirFunction *wrapper =
        mir_build_const_curried_wrapper(builder, app, ctx, callee);
    return wrapper ? mir_fn_ref(builder, type, app, wrapper) : MIR_NO_VALUE;
  }

  if (!type || !is_closure(type) || !type->closure_meta) {

    fprintf(stderr,
            "MIR lowering expected partial application to produce a closure\n");
    print_ast_err(app);
    return MIR_NO_VALUE;
  }

  Type *impl_type = mir_closure_callable_type(arena, type);
  MirFunction *wrapper =
      mir_build_env_curried_wrapper(builder, app, ctx, callee, impl_type);
  if (!wrapper) {
    return MIR_NO_VALUE;
  }

  MirValueIdVec fields = {0};
  Type *capture_type = callee->type;
  for (size_t i = 0; i < app->data.AST_APPLICATION.len; i++) {
    MirValueId value =
        mir_expr(builder, app->data.AST_APPLICATION.args + i, ctx);
    if (value == MIR_NO_VALUE) {
      return MIR_NO_VALUE;
    }
    if (capture_type && capture_type->kind == T_FN) {
      mir_specialize_captured_fn(builder, value, capture_type->data.T_FN.from);
      capture_type = capture_type->data.T_FN.to;
    }
    mir_value_id_vec_push(arena, &fields, value);
  }

  MirValueId fn = mir_fn_ref(builder, impl_type, app, wrapper);
  MirValueId env = mir_closure_env(builder, type->closure_meta, app, fields);
  return mir_emit_closure(builder, type, app, fn, env, wrapper);
}

// A direct recursive reference points to code. Its environment is already in scope.
static MirValueId mir_self_env(MirFunction *fn, MirInstr *callee) {
  if (!callee || callee->kind != MIR_FN_REF || callee->data.fn_ref.fn != fn ||
      !is_closure(fn->type) || !fn->type->closure_meta || !fn->params.len) {
    return MIR_NO_VALUE;
  }

  callee->type = mir_closure_callable_type(fn->arena, fn->type);
  mir_function_set_value_type(fn, callee->result, callee->type);
  return fn->params.items[0].value;
}

MirValueId mir_application(MirBuilder *builder, Type *type, Ast *ast,
                           MirCtx *ctx) {

  Ast *flat = mir_application_flatten_if_saturated(
      builder && builder->program ? builder->program->arena : NULL, ast);
  if (flat != ast) {
    ast = flat;
    type = ast->type;
  }

  Ast *function = ast->data.AST_APPLICATION.function;
  Type *function_type = function ? function->type : NULL;
  MirBuiltinSymbol *builtin = NULL;

  if (function && function->tag == AST_IDENTIFIER) {
    builtin = mir_program_lookup_builtin(builder->program,
                                         function->data.AST_IDENTIFIER.value);
    if (builtin && builtin->kind == MIR_BUILTIN_SYMBOL_EXTENSION &&
        ast->data.AST_APPLICATION.len == 1 && ast->data.AST_APPLICATION.args &&
        ast->data.AST_APPLICATION.args->tag == AST_LAMBDA) {
      return builtin->handler ? builtin->handler(builder, ast, ctx, builtin)
                              : MIR_NO_VALUE;
    }

    if (builtin && builtin->handler) {
      MirValueId value = builtin->handler(builder, ast, ctx, builtin);
      if (value != MIR_NO_VALUE) {
        return value;
      }
      if (builtin->kind == MIR_BUILTIN_SYMBOL_EXTENSION) {
        builtin = NULL;
      }
    }

    MirSymbol *custom_symbol = mir_resolve_ast_symbol(builder, function, ctx);
    if (custom_symbol && custom_symbol->kind == MIR_SYMBOL_CUSTOM &&
        custom_symbol->as.custom.handler) {
      MirValueId value =
          custom_symbol->as.custom.handler(builder, ast, ctx, custom_symbol);
      if (value != MIR_NO_VALUE) {
        return value;
      }
    }

    MirValueId constructor = mir_constructor_call(
        builder, ast, ast->type, function->data.AST_IDENTIFIER.value,
        ast->data.AST_APPLICATION.args, ast->data.AST_APPLICATION.len, ctx);
    if (constructor != MIR_NO_VALUE) {
      return constructor;
    }

    constructor = mir_record_constructor_call(
        builder, ast, ast->type, function->data.AST_IDENTIFIER.value,
        ast->data.AST_APPLICATION.args, ast->data.AST_APPLICATION.len, ctx);
    if (constructor != MIR_NO_VALUE) {
      return constructor;
    }
  }

  if (function && function->tag == AST_RECORD_ACCESS) {
    MirSymbol *custom_symbol = mir_resolve_ast_symbol(builder, function, ctx);
    if (custom_symbol && custom_symbol->kind == MIR_SYMBOL_CUSTOM &&
        custom_symbol->as.custom.handler) {
      MirValueId value =
          custom_symbol->as.custom.handler(builder, ast, ctx, custom_symbol);
      if (value != MIR_NO_VALUE) {
        return value;
      }
    }

    if (function->data.AST_RECORD_ACCESS.member &&
        function->data.AST_RECORD_ACCESS.member->tag == AST_IDENTIFIER) {
      const char *constructor_name =
          function->data.AST_RECORD_ACCESS.member->data.AST_IDENTIFIER.value;
      MirValueId constructor = mir_constructor_call(
          builder, ast, ast->type, constructor_name,
          ast->data.AST_APPLICATION.args, ast->data.AST_APPLICATION.len, ctx);
      if (constructor != MIR_NO_VALUE) {
        return constructor;
      }

      constructor = mir_record_constructor_call(
          builder, ast, ast->type, constructor_name,
          ast->data.AST_APPLICATION.args, ast->data.AST_APPLICATION.len, ctx);
      if (constructor != MIR_NO_VALUE) {
        return constructor;
      }
    }
  }

  if (mir_application_is_partial(ast)) {
    return mir_partial_application(builder, type, ast, ctx);
  }

  MirInstr call = mir_make_instr(MIR_CALL, type, ast);
  MirArena *arena = builder->fn->arena;

  mir_emit_call_init(
      &call, MIR_NO_VALUE, builtin,
      mir_application_expected_callee_type(arena, ast, function_type));

  if (!builtin) {
    MirValueId callee_value =
        mir_expr(builder, ast->data.AST_APPLICATION.function, ctx);
    if (callee_value == MIR_NO_VALUE) {
      return MIR_NO_VALUE;
    }

    Type *callee_value_type =
        mir_function_value_type(builder->fn, callee_value);
    if (is_coroutine_constructor_type(function_type)) {
      call.kind = MIR_CORO_NEW;
      if (is_closure(function_type) && function_type->closure_meta) {
        MirInstr *callee_def =
            mir_function_find_def_instr(builder->fn, callee_value);
        if (callee_def && callee_def->kind == MIR_CALL &&
            callee_def->type != function_type) {
          mir_update_call_result_type(builder, callee_def, function_type);
        } else if (callee_def && callee_def->kind == MIR_CONSTRUCT &&
                   callee_def->data.construct.kind == MIR_CONSTRUCT_CLOSURE &&
                   callee_def->type != function_type) {
          mir_update_closure_value_type(builder, callee_def, function_type);
        }

        MirValueId env = mir_closure_get_env(
            builder, function_type->closure_meta, function, callee_value);
        Type *callable_type = mir_closure_callable_type(arena, function_type);
        MirValueId fn =
            mir_closure_fn(builder, callable_type, function, callee_value);
        if (env == MIR_NO_VALUE || fn == MIR_NO_VALUE) {
          return MIR_NO_VALUE;
        }

        call.data.call.callee = fn;
        call.data.call.callee_type = callable_type;
        mir_call_push_operand(arena, &call, env, MIR_OPERAND_USE_BORROW);

        if (!mir_call_push_application_args(builder, &call, ast, ctx, arena,
                                            function_type)) {
          return MIR_NO_VALUE;
        }

        mir_specialize_call_fn_ref_operands(builder, &call);
        mir_call_apply_callee_summary(builder, &call);
        return mir_builder_append_instr(builder, call);
      }

      call.data.call.callee = callee_value;
      if (!mir_call_push_application_args(builder, &call, ast, ctx, arena,
                                          function_type)) {
        return MIR_NO_VALUE;
      }
      mir_specialize_call_fn_ref_operands(builder, &call);
      call.data.call.specialized_name =
          mir_call_specialized_name(builder, &call);
      MirFunction *specialized =
          mir_materialize_call_specialization(builder, &call);
      if (specialized) {
        call.data.call.specialized_name = specialized->name;
        call.data.call.specialized_fn = specialized;
      }
      mir_call_apply_callee_summary(builder, &call);
      return mir_builder_append_instr(builder, call);
    }

    if (is_coroutine_type(function_type) ||
        is_coroutine_type(callee_value_type)) {
      if (!mir_application_has_only_void_arg(ast)) {
        fprintf(stderr,
                "MIR lowering only supports nullary coroutine resume calls\n");
        return MIR_NO_VALUE;
      }
      call.kind = MIR_CORO_NEXT;
      call.data.call.callee = callee_value;
      call.data.call.callee_type = callee_value_type;
      return mir_builder_append_instr(builder, call);
    }
    if (is_closure(function_type) && function_type->closure_meta) {
      MirInstr *callee_def =
          mir_function_find_def_instr(builder->fn, callee_value);
      if (callee_def && callee_def->kind == MIR_CALL &&
          callee_def->type != function_type) {
        mir_update_call_result_type(builder, callee_def, function_type);
      } else if (callee_def && callee_def->kind == MIR_CONSTRUCT &&
                 callee_def->data.construct.kind == MIR_CONSTRUCT_CLOSURE &&
                 callee_def->type != function_type) {
        mir_update_closure_value_type(builder, callee_def, function_type);
      }

      MirValueId env = mir_self_env(builder->fn, callee_def);
      MirValueId fn = callee_value;
      Type *callable_type = mir_closure_callable_type(arena, function_type);
      if (env == MIR_NO_VALUE) {
        env = mir_closure_get_env(builder, function_type->closure_meta, function,
                                  callee_value);
        fn = mir_closure_fn(builder, callable_type, function, callee_value);
      }
      if (env == MIR_NO_VALUE || fn == MIR_NO_VALUE) {
        return MIR_NO_VALUE;
      }

      call.data.call.callee = fn;
      call.data.call.callee_type = callable_type;
      mir_call_push_operand(arena, &call, env, MIR_OPERAND_USE_BORROW);

      if (!mir_call_push_application_args(builder, &call, ast, ctx, arena,
                                          function_type)) {
        return MIR_NO_VALUE;
      }

      mir_specialize_call_fn_ref_operands(builder, &call);
      mir_call_apply_callee_summary(builder, &call);
      return mir_builder_append_instr(builder, call);
    }

    call.data.call.callee = callee_value;
    if (!mir_call_push_application_args(builder, &call, ast, ctx, arena,
                                        function_type)) {
      return MIR_NO_VALUE;
    }

    // Specialize direct generic module members before LLVM sees the call.
    MirInstr *callee_def =
        mir_function_find_def_instr(builder->fn, call.data.call.callee);
    if (callee_def && callee_def->kind == MIR_FN_REF &&
        call.data.call.callee_type &&
        !mir_type_has_type_vars(call.data.call.callee_type)) {
      mir_refine_generic_call(builder, &call, callee_def->data.fn_ref.fn);
      mir_specialize_fn_ref_instr(builder->program, callee_def,
                                  call.data.call.callee_type);
    }
    mir_specialize_call_fn_ref_operands(builder, &call);
    call.data.call.specialized_name = mir_call_specialized_name(builder, &call);
    MirFunction *specialized =
        mir_materialize_call_specialization(builder, &call);
    if (specialized) {
      call.data.call.specialized_name = specialized->name;
      call.data.call.specialized_fn = specialized;
    }
    mir_call_apply_callee_summary(builder, &call);
    return mir_builder_append_instr(builder, call);
  }

  if (!mir_call_push_application_args(builder, &call, ast, ctx, arena,
                                      function_type)) {
    return MIR_NO_VALUE;
  }
  mir_specialize_call_fn_ref_operands(builder, &call);
  mir_call_apply_callee_summary(builder, &call);
  return mir_builder_append_instr(builder, call);
}

static MirValueId mir_body(MirBuilder *builder, Ast *ast, MirCtx *ctx) {
  MirValueId last = MIR_NO_VALUE;
  for (AstList *item = ast->data.AST_BODY.stmts; item; item = item->next) {
    if (item->ast && item->ast->tag == AST_TYPE_DECL) {
      continue;
    }
    if (builder && builder->block &&
        builder->block->term.kind != MIR_TERM_NONE) {
      break;
    }
    last = mir_expr(builder, item->ast, ctx);
    if (last == MIR_NO_VALUE) {
      break;
    }
  }
  return last;
}

static Ast *mir_get_test_module_ast(Ast *ast) {
  if (!ast) {
    return NULL;
  }

  if (ast->tag == AST_LET && ast->data.AST_LET.binding &&
      ast->data.AST_LET.binding->tag == AST_IDENTIFIER &&
      strcmp(ast->data.AST_LET.binding->data.AST_IDENTIFIER.value, "test") ==
          0) {
    return ast->data.AST_LET.expr;
  }

  if (ast->tag == AST_BODY) {
    for (AstList *item = ast->data.AST_BODY.stmts; item; item = item->next) {
      Ast *stmt = item->ast;
      if (stmt && stmt->tag == AST_LET && stmt->data.AST_LET.binding &&
          stmt->data.AST_LET.binding->tag == AST_IDENTIFIER &&
          strcmp(stmt->data.AST_LET.binding->data.AST_IDENTIFIER.value,
                 "test") == 0) {
        return stmt->data.AST_LET.expr;
      }
    }
  }

  return NULL;
}

static AstList *mir_test_module_stmts(MirArena *arena, Ast *test_module_ast) {
  if (!test_module_ast || test_module_ast->tag != AST_MODULE ||
      !test_module_ast->data.AST_LAMBDA.body) {
    return NULL;
  }

  Ast *body = test_module_ast->data.AST_LAMBDA.body;
  if (body->tag == AST_BODY) {
    return body->data.AST_BODY.stmts;
  }

  AstList *single =
      mir_arena_alloc(arena, sizeof(AstList), MIR_ALIGNOF(AstList));
  if (!single) {
    return NULL;
  }
  *single = (AstList){.ast = body, .next = NULL};
  return single;
}

static bool mir_is_test_binding(Ast *stmt) {
  return stmt && stmt->tag == AST_LET && stmt->data.AST_LET.binding &&
         stmt->data.AST_LET.binding->tag == AST_IDENTIFIER &&
         strncmp(stmt->data.AST_LET.binding->data.AST_IDENTIFIER.value, "test",
                 4) == 0;
}

static MirValueId mir_bool_and_values(MirBuilder *builder, Ast *origin,
                                      MirValueId lhs, MirValueId rhs) {
  if (!builder || !builder->fn || !builder->block || lhs == MIR_NO_VALUE ||
      rhs == MIR_NO_VALUE || builder->block->term.kind != MIR_TERM_NONE) {
    return MIR_NO_VALUE;
  }

  MirBlock *true_block = mir_function_add_block(builder->fn, "test.and.true");
  MirBlock *false_block = mir_function_add_block(builder->fn, "test.and.false");
  MirBlock *cont_block = mir_function_add_block(builder->fn, "test.and.cont");
  if (!true_block || !false_block || !cont_block) {
    return MIR_NO_VALUE;
  }

  mir_builder_set_cond(builder, lhs, true_block->id, false_block->id);

  MirPhiIncomingVec incoming = {0};

  mir_builder_position_at_end(builder, true_block);
  mir_phi_incoming_vec_push(
      builder->fn->arena, &incoming,
      (MirPhiIncoming){.block = true_block->id, .value = rhs});
  mir_builder_set_br(builder, cont_block->id);

  mir_builder_position_at_end(builder, false_block);
  MirValueId false_value = mir_const_bool(builder, &t_bool, origin, false);
  if (false_value == MIR_NO_VALUE) {
    return MIR_NO_VALUE;
  }
  mir_phi_incoming_vec_push(
      builder->fn->arena, &incoming,
      (MirPhiIncoming){.block = false_block->id, .value = false_value});
  mir_builder_set_br(builder, cont_block->id);

  mir_builder_position_at_end(builder, cont_block);
  return mir_phi(builder, &t_bool, origin, incoming);
}

static const char *mir_identifier_name(Ast *ast) {
  if (!ast || ast->tag != AST_IDENTIFIER) {
    return NULL;
  }
  return ast->data.AST_IDENTIFIER.value;
}

static const char *mir_module_name(MirProgram *program, MirModuleId module_id) {
  MirModule *module = mir_program_get_module(program, module_id);
  return module ? module->name : NULL;
}

static const char *mir_qualified_symbol_name(MirProgram *program, MirCtx *ctx,
                                             const char *name) {
  if (!program || !program->arena || !name || !ctx ||
      ctx->current_module == MIR_NO_MODULE ||
      ctx->current_module == program->root_module) {
    return mir_arena_strdup(program ? program->arena : NULL, name);
  }

  const char *module_name = mir_module_name(program, ctx->current_module);
  if (!module_name || module_name[0] == '\0') {
    return mir_arena_strdup(program->arena, name);
  }
  return mir_arena_printf(program->arena, "%s.%s", module_name, name);
}

static const char *mir_scoped_function_name(MirBuilder *builder, MirCtx *ctx,
                                            const char *name) {
  if (!builder || !builder->program || !builder->program->arena || !name) {
    return NULL;
  }

  const char *base = NULL;
  if (ctx && ctx->export_bindings) {
    base = mir_qualified_symbol_name(builder->program, ctx, name);
  } else if (builder->fn && builder->fn->name) {
    base = mir_arena_printf(builder->program->arena, "%s.%s", builder->fn->name,
                            name);
  } else {
    const char *module_name =
        ctx ? mir_module_name(builder->program, ctx->current_module) : NULL;
    base = module_name && module_name[0] != '\0'
               ? mir_arena_printf(builder->program->arena, "%s.%s", module_name,
                                  name)
               : mir_arena_strdup(builder->program->arena, name);
  }

  return mir_unique_function_name(builder->program, base);
}

static const char *mir_global_storage_name(MirBuilder *builder, MirCtx *ctx,
                                           const char *name) {
  if (!builder || !builder->program || !builder->program->arena || !name) {
    return NULL;
  }

  const char *qualified =
      mir_qualified_symbol_name(builder->program, ctx, name);
  if (!qualified) {
    return NULL;
  }
  return mir_arena_printf(builder->program->arena, "$global.%s", qualified);
}

static MirValueId mir_global_load(MirBuilder *builder, Type *type, Ast *origin,
                                  const char *global_name, int global_slot) {
  if (!builder || !global_name) {
    return MIR_NO_VALUE;
  }

  MirInstr instr = mir_make_instr(MIR_OP, type, origin);
  instr.data.op.kind = MIR_OP_KIND_GLOBAL_LOAD;
  instr.data.op.argc = 0;
  instr.data.op.global_name = global_name;
  instr.data.op.global_slot = global_slot;
  return mir_builder_append_instr(builder, instr);
}

static MirValueId mir_global_store(MirBuilder *builder, Type *type, Ast *origin,
                                   const char *global_name, int global_slot,
                                   MirValueId value) {
  if (!builder || !global_name || value == MIR_NO_VALUE) {
    return MIR_NO_VALUE;
  }

  MirInstr instr = mir_make_instr(MIR_OP, &t_void, origin);
  instr.data.op.kind = MIR_OP_KIND_GLOBAL_STORE;
  instr.data.op.argc = 1;
  instr.data.op.operands[0] = value;
  instr.data.op.to_type = type;
  instr.data.op.global_name = global_name;
  instr.data.op.global_slot = global_slot;
  return mir_builder_append_instr(builder, instr);
}

static const char *mir_scoped_lambda_name(MirBuilder *builder, MirCtx *ctx,
                                          Ast *lambda) {
  if (!builder || !builder->program || !lambda || lambda->tag != AST_LAMBDA) {
    return NULL;
  }

  const char *name =
      mir_lambda_name(builder->program->arena, lambda, "<anonymous>");
  if (!name) {
    return NULL;
  }
  if (strcmp(name, "<anonymous>") != 0) {
    return mir_unique_function_name(builder->program, name);
  }

  return mir_scoped_function_name(builder, ctx, name);
}

static bool mir_ctx_should_export(MirCtx *ctx, Ast *binding) {
  return ctx && ctx->export_bindings && binding &&
         binding->tag == AST_IDENTIFIER && !ast_is_placeholder_id(binding);
}

static bool mir_bind_export_symbol(MirBuilder *builder, MirCtx *ctx,
                                   const char *name, MirSymbol *symbol) {
  if (!builder || !builder->program || !ctx || !name || !symbol) {
    return false;
  }
  symbol->owner_module = ctx->current_module;
  bool ok = true;
  if (ctx->frame) {
    ok = mir_ctx_bind_symbol(ctx, name, symbol);
  }
  if (ctx->current_module != MIR_NO_MODULE) {
    ok = mir_module_bind_symbol(builder->program, ctx->current_module, name,
                                symbol) &&
         ok;
  }
  return ok;
}

static MirSymbol *mir_open_import_member_symbol(
    MirBuilder *builder, MirCtx *ctx, const char *member_name,
    MirSymbol *exported, const char *import_path, const char *import_name) {
  if (!builder || !ctx || !member_name || !exported || !import_path) {
    return NULL;
  }

  MirSymbol *symbol =
      mir_symbol_new(mir_scope_arena(ctx), exported->kind, exported->type,
                     exported->origin, ctx->current_module);
  if (!symbol) {
    return NULL;
  }

  symbol->as = exported->as;
  // Opened globals cross function boundaries; reload them from storage.
  symbol->global_value = exported->kind == MIR_SYMBOL_GLOBAL
                             ? MIR_NO_VALUE
                             : exported->global_value;
  symbol->global_slot = exported->global_slot;
  symbol->module_path = mir_scope_strdup(ctx, import_path);
  symbol->module_member_name = mir_scope_strdup(ctx, member_name);
  symbol->module_import_name = mir_scope_strdup(ctx, import_name);
  if (!symbol->module_path || !symbol->module_member_name) {
    return NULL;
  }

  return symbol;
}

static bool mir_bind_function_symbol(MirBuilder *builder, MirCtx *ctx,
                                     const char *name, MirFunction *fn,
                                     Ast *origin, bool export_symbol) {
  if (!builder || !builder->program || !ctx || !name || !fn) {
    return false;
  }

  MirSymbol *symbol = mir_symbol_new(mir_scope_arena(ctx),
                                     fn->is_extern ? MIR_SYMBOL_EXTERN_FUNCTION
                                                   : MIR_SYMBOL_FUNCTION,
                                     fn->type, origin, ctx->current_module);
  if (!symbol) {
    return false;
  }
  symbol->as.function = fn;

  if (export_symbol) {
    return mir_bind_export_symbol(builder, ctx, name, symbol);
  }

  return mir_ctx_bind_symbol(ctx, name, symbol);
}

static MirFunction *mir_value_fn_ref_target(MirProgram *program,
                                            MirFunction *fn, MirValueId value) {
  MirInstr *instr = mir_function_find_def_instr(fn, value);
  if (!instr || instr->kind != MIR_FN_REF || !instr->data.fn_ref.fn) {
    return NULL;
  }
  return instr->data.fn_ref.fn;
}

static bool mir_export_fn_ref_binding(MirBuilder *builder, MirCtx *ctx,
                                      Ast *binding, MirValueId value,
                                      bool is_extern) {
  if (!mir_ctx_should_export(ctx, binding)) {
    return true;
  }

  const char *name = mir_identifier_name(binding);
  MirFunction *target =
      mir_value_fn_ref_target(builder->program, builder->fn, value);
  if (!target) {
    return false;
  }

  MirSymbol *symbol = mir_symbol_new(
      mir_scope_arena(ctx),
      is_extern ? MIR_SYMBOL_EXTERN_FUNCTION : MIR_SYMBOL_FUNCTION,
      target->type, binding, ctx->current_module);
  if (!symbol) {
    return false;
  }
  symbol->as.function = target;
  return mir_bind_export_symbol(builder, ctx, name, symbol);
}

static bool mir_export_expr_binding(MirBuilder *builder, MirCtx *ctx,
                                    Ast *binding, Ast *expr, MirValueId value) {
  if (!mir_ctx_should_export(ctx, binding) || !expr) {
    return true;
  }

  Type *type = expr->type ? expr->type : binding->type;
  if (!type && builder && builder->fn) {
    type = mir_function_value_type(builder->fn, value);
  }
  if (!type || type->kind == T_VOID) {
    return true;
  }

  const char *name = mir_identifier_name(binding);
  if (!name) {
    return true;
  }
  if (ctx && ctx->frame && ctx->frame->table) {
    MirSymbol *existing = ht_get(ctx->frame->table, name);
    if (existing && existing->kind == MIR_SYMBOL_CUSTOM) {
      existing->generation = mir_current_generation;
      return true;
    }
  }
  const char *global_name = mir_global_storage_name(builder, ctx, name);

  // Reuse the storage slot of an existing durable MIR_SYMBOL_GLOBAL for
  // this qualified name (re-binding `x` in a later input), else allocate a fresh
  // slot from the root frame's counter. The slot indexes the
  // process-global storage array, so a store in one REPL input loads in
  // a later input via the same C array slot.
  int global_slot = -1;
  if (ctx && ctx->frame) {
    for (MirStackFrame *frame = ctx->frame; frame; frame = frame->next) {
      if (!frame->table) {
        continue;
      }
      MirSymbol *existing = ht_get(frame->table, name);
      if (existing && existing->kind == MIR_SYMBOL_GLOBAL &&
          existing->as.global_name && global_name &&
          strcmp(existing->as.global_name, global_name) == 0 &&
          existing->global_slot >= 0) {
        global_slot = existing->global_slot;
        break;
      }
    }
  }
  if (global_slot < 0) {
    global_slot = mir_durable_alloc_global_slot(ctx);
  } else if (ylc_config.debug_codegen) {
    // Hook point for future rebind handling: a durable global with this
    // name already exists, so this store reuses its storage slot rather
    // than allocating a new one. Logged only under --debug-codegen.
    fprintf(stderr,
            "[mir] rebind durable global `%s` (slot %d) in program gen %u\n",
            name ? name : "<anonymous>", global_slot,
            builder && builder->program ? builder->program->generation : 0u);
  }

  if (!global_name || mir_global_store(builder, type, expr, global_name,
                                       global_slot, value) == MIR_NO_VALUE) {
    return false;
  }

  MirSymbol *symbol = mir_symbol_new(mir_scope_arena(ctx), MIR_SYMBOL_GLOBAL,
                                     type, expr, ctx->current_module);
  if (!symbol) {
    return false;
  }
  // The global_name string is arena-owned (mir_global_storage_name uses
  // mir_arena_printf). For a persistent top-level frame (malloc-backed
  // symbol) the arena will be freed when this MirProgram is destroyed,
  // leaving symbol->as.global_name dangling; strdup into malloc so the
  // name survives across REPL inputs.
  if (!mir_scope_arena(ctx) && global_name) {
    char *persistent_name = strdup(global_name);
    if (persistent_name) {
      global_name = persistent_name;
    }
  }
  symbol->as.global_name = global_name;
  symbol->global_slot = global_slot;
  return mir_bind_export_symbol(builder, ctx, name, symbol);
}

static bool mir_current_binding_is_custom_symbol(MirCtx *ctx, Ast *binding) {
  const char *name = mir_identifier_name(binding);
  if (!ctx || !ctx->frame || !ctx->frame->table || !name) {
    return false;
  }
  MirSymbol *symbol = ht_get(ctx->frame->table, name);
  return symbol && symbol->kind == MIR_SYMBOL_CUSTOM;
}

static MirValueId mir_lambda_value(MirBuilder *builder, Ast *expr, MirCtx *ctx,
                                   const char *fn_name,
                                   const char *binding_name,
                                   bool export_binding) {
  if (!fn_name) {
    fn_name = mir_lambda_name(builder->program->arena, expr, "<anonymous>");
  }

  // Durable allocation: top-level non-capturing functions allocate their
  // MirFunction/blocks/instrs from the persistent arena held by the REPL
  // session, so the body survives mir_program_destroy and re-resolves
  // across inputs via the durable MIR_SYMBOL_FUNCTION (MirFunction *).
  // Nested callback code shares its owner's lifetime; captures remain separate.
  MirArena *durable = NULL;
  bool is_closure_fn = is_closure(expr->type) && expr->type->closure_meta;
  if (!is_closure_fn ||
      builder->fn->arena == builder->program->durable_arena) {
    durable = mir_function_arena(builder, ctx);
  }
  MirArena *alloc_arena = durable ? durable : builder->program->arena;

  MirFunction *fn = mir_program_add_function_arena(
      builder->program, fn_name, expr->type, expr, alloc_arena);
  if (!fn) {
    return MIR_NO_VALUE;
  }
  if (binding_name && ctx) {
    bool should_export = export_binding && ctx->export_bindings;
    if (!mir_bind_function_symbol(builder, ctx, binding_name, fn, expr,
                                  should_export)) {
      return MIR_NO_VALUE;
    }
  }
  mir_populate_function_body(builder->program, fn, expr, ctx, binding_name);

  Type *fn_ref_type =
      is_closure(expr->type)
          ? mir_closure_callable_type(builder->fn->arena, expr->type)
          : expr->type;
  MirValueId fn_ref = mir_fn_ref(builder, fn_ref_type, expr, fn);
  if (!is_closure(expr->type) || !expr->type->closure_meta) {
    return fn_ref;
  }

  // Capture operands must survive subsequent REPL compilations with their owner.
  MirArena *arena = builder->fn->arena;
  MirValueIdVec fields = {0};
  for (AstList *closed = expr->data.AST_LAMBDA.closed_vals; closed;
       closed = closed->next) {
    MirValueId value = mir_expr(builder, closed->ast, ctx);
    if (value == MIR_NO_VALUE) {
      return MIR_NO_VALUE;
    }
    mir_value_id_vec_push(arena, &fields, value);
  }

  MirValueId env =
      mir_closure_env(builder, expr->type->closure_meta, expr, fields);
  if (env == MIR_NO_VALUE) {
    return MIR_NO_VALUE;
  }
  return mir_emit_closure(builder, expr->type, expr, fn_ref, env, fn);
}

static MirValueId mir_extern_fn_value(MirBuilder *builder, Ast *expr,
                                      const char *fn_name, MirCtx *ctx) {
  if (!builder || !builder->program || !expr || expr->tag != AST_EXTERN_FN) {
    return MIR_NO_VALUE;
  }

  if (!fn_name) {
    fn_name = mir_obj_name(builder->program->arena,
                           expr->data.AST_EXTERN_FN.fn_name, "<extern>");
  }

  /* Top-level extern bindings must outlive the defining MirProgram so the
     durable MIR_SYMBOL_EXTERN_FUNCTION (MirFunction *) stays valid across
     REPL inputs (mir_register_durable_functions re-uses it). Allocate the
     extern MirFunction from the persistent durable arena when present, like
     top-level non-capturing lambdas (see mir_lambda_value). */
  MirArena *durable = mir_function_arena(builder, ctx);
  MirArena *alloc_arena = durable ? durable : builder->program->arena;
  MirFunction *fn = mir_program_add_extern_function_arena(
      builder->program, fn_name, expr->type, expr, alloc_arena);
  // TODO: When an inline extern function expression is used as a first-class
  // value and its signature contains ABI-sensitive view types (Array/String),
  // return an internal-ABI adapter wrapper instead of the raw extern fn_ref.
  // This keeps higher-order calls ABI-uniform while direct extern calls can
  // still be lowered with the C ABI.
  return fn ? mir_fn_ref(builder, expr->type, expr, fn) : MIR_NO_VALUE;
}

static bool mir_compile_module_body(MirBuilder *builder, Ast *module_ast,
                                    MirCtx *module_ctx) {
  if (!builder || !module_ast || module_ast->tag != AST_MODULE ||
      !module_ast->data.AST_LAMBDA.body || !module_ctx) {
    return false;
  }

  Ast *body = module_ast->data.AST_LAMBDA.body;
  // Imports temporarily own generated definitions, then return to their caller.
  MirModuleId previous = builder->program->build_module;
  builder->program->build_module = module_ctx->current_module;
  MirValueId value = body->tag == AST_BODY
                         ? mir_body(builder, body, module_ctx)
                         : mir_expr(builder, body, module_ctx);
  builder->program->build_module = previous;
  return value != MIR_NO_VALUE;
}

static Type *mir_module_result_type(Type *type) {
  Type *cur = type;
  while (cur && cur->kind == T_FN) {
    cur = cur->data.T_FN.to;
  }
  return cur && cur->kind == T_MODULE ? cur : NULL;
}

static ModuleTypeMeta *mir_module_type_meta(Type *type) {
  Type *module_type = mir_module_result_type(type);
  return module_type ? (ModuleTypeMeta *)module_type->meta : NULL;
}

static bool mir_module_param_is_type(Ast *param, Ast *annotation) {
  return param && param->tag == AST_IDENTIFIER && annotation == NULL;
}

static bool mir_bind_specialized_module_param(MirBuilder *builder,
                                              MirCtx *parent_ctx,
                                              MirCtx *module_ctx,
                                              Ast *param_ast, Ast *arg_ast) {
  if (!builder || !parent_ctx || !module_ctx || !param_ast || !arg_ast) {
    return false;
  }

  MirValueId value = mir_expr(builder, arg_ast, parent_ctx);
  if (value == MIR_NO_VALUE ||
      !mir_bind_pattern(builder, module_ctx, param_ast, value, arg_ast->type)) {
    return false;
  }

  if (param_ast->tag != AST_IDENTIFIER || ast_is_placeholder_id(param_ast)) {
    return true;
  }

  MirFunction *target =
      mir_value_fn_ref_target(builder->program, builder->fn, value);
  if (!target) {
    return true;
  }

  return mir_bind_function_symbol(builder, module_ctx,
                                  param_ast->data.AST_IDENTIFIER.value, target,
                                  arg_ast, true);
}

/* Find a module in `program` whose source `path` matches and which has already
   been compiled (its init function and members were built). Importing a module
   that was already compiled (e.g. logistic opens autograd3, then imports
   graph_compile which also opens autograd3) used to recompile the whole module
   under a new qualified name, duplicating every function's LLVM lowering.
   Reusing the already-compiled module's exports avoids that duplication. */
static MirModule *mir_program_find_compiled_module_by_path(MirProgram *program,
                                                           const char *path) {
  if (!program || !path) {
    return NULL;
  }
  for (size_t i = 0; i < program->modules.len; i++) {
    MirModule *m = program->modules.items ? program->modules.items[i] : NULL;
    if (!m || !m->path || strcmp(m->path, path) != 0) {
      continue;
    }
    if (m->init == MIR_NO_FUNCTION) {
      continue;
    }
    return m;
  }
  return NULL;
}

/* Copy every export (name -> MirSymbol) from `src` into `dst`, sharing the same
   underlying function/value so member references resolve to the
   already-compiled functions instead of newly recompiled copies. */
static void mir_module_share_exports(MirProgram *program, MirModule *dst,
                                     MirModule *src) {
  if (!program || !dst || !src) {
    return;
  }
  hti it = ht_iterator(&src->exports);
  while (ht_next(&it)) {
    MirSymbol *exported = it.value;
    if (!exported) {
      continue;
    }
    ht_set(&dst->exports, it.key, exported);
  }
}

static MirFunction *mir_build_module_init_fn(MirBuilder *parent_builder,
                                             MirModule *module, Ast *module_ast,
                                             MirCtx *module_ctx) {
  if (!parent_builder || !parent_builder->program || !module || !module_ast ||
      !module_ctx) {
    return NULL;
  }

  /* If this module's source path was already compiled in this program (e.g.
     autograd3 opened directly by the importer and again by an imported module),
     reuse the already-built functions instead of recompiling a duplicate. */
  if (module->path) {
    MirModule *existing = mir_program_find_compiled_module_by_path(
        parent_builder->program, module->path);
    if (existing && existing != module) {
      mir_module_share_exports(parent_builder->program, module, existing);
      /* A trivial init fn so the module has an entry point without recompiling
         its body. */
      const char *init_name = mir_arena_printf(
          parent_builder->program->arena, "$%s_module_init.reuse",
          module->name ? module->name : "");
      Type *init_type = type_fn(&t_void, &t_void);
      MirFunction *init_fn = mir_program_add_function(
          parent_builder->program, init_name, init_type, module_ast);
      if (!init_fn) {
        return NULL;
      }
      module->init = init_fn->id;
      init_fn->definition_module = module->id;
      init_fn->materialization_module = module->id;
      MirBlock *entry = mir_function_add_block(init_fn, "entry");
      if (!entry) {
        return NULL;
      }
      MirBuilder init_builder;
      mir_builder_init(&init_builder, parent_builder->program, init_fn);
      mir_builder_position_at_end(&init_builder, entry);
      mir_builder_set_return(
          &init_builder, mir_const_void(&init_builder, &t_void, module_ast));
      return init_fn;
    }
  }

  const char *init_name =
      mir_arena_printf(parent_builder->program->arena, "$%s_module_init",
                       module->name ? module->name : "");
  Type *init_type = type_fn(&t_void, &t_void);
  MirFunction *init_fn = mir_program_add_function(
      parent_builder->program, init_name, init_type, module_ast);
  if (!init_fn) {
    return NULL;
  }
  module->init = init_fn->id;
  init_fn->definition_module = module->id;
  init_fn->materialization_module = module->id;

  MirBlock *entry = mir_function_add_block(init_fn, "entry");
  if (!entry) {
    return NULL;
  }

  MirBuilder init_builder;
  mir_builder_init(&init_builder, parent_builder->program, init_fn);
  mir_builder_position_at_end(&init_builder, entry);

  if (!mir_compile_module_body(&init_builder, module_ast, module_ctx)) {
    return NULL;
  }

  // Type declarations emit no instructions, but cached imports need their schemes.
  if (module->type && module->type->kind == T_MODULE) {
    for (TypeEnv *e = module->type->data.T_MODULE.env; e; e = e->next) {
      if ((e->md.type != BT_TYPE_DECL && e->md.type != BT_TYPE_CONSTRUCTOR) ||
          ht_get(&module->exports, e->name)) {
        continue;
      }

      MirSymbol *type = mir_symbol_new(init_fn->arena, MIR_SYMBOL_TYPE, e->type,
                                       module_ast, module->id);
      if (!mir_module_bind_symbol(init_builder.program, module->id, e->name, type)) {
        return NULL;
      }
    }
  }

  if (init_builder.block && init_builder.block->term.kind == MIR_TERM_NONE) {
    mir_builder_set_return(&init_builder,
                           mir_const_void(&init_builder, &t_void, module_ast));
  }

  return init_fn;
}

static bool mir_emit_call_to_fn(MirBuilder *builder, MirFunction *callee,
                                Ast *origin) {
  if (!builder || !builder->program || !callee || !origin) {
    return false;
  }

  MirValueId callee_ref = mir_fn_ref(builder, callee->type, origin, callee);
  if (callee_ref == MIR_NO_VALUE) {
    return false;
  }
  MirInstr call = mir_make_instr(MIR_CALL, &t_void, origin);
  mir_emit_call_init(&call, callee_ref, NULL, callee->type);
  mir_call_apply_callee_summary(builder, &call);
  return mir_builder_append_instr(builder, call) != MIR_NO_VALUE;
}

static MirValueId mir_specialized_module_binding_value(MirBuilder *builder,
                                                       Ast *ast, MirCtx *ctx) {
  if (!builder || !builder->program || !ast || ast->tag != AST_LET || !ctx ||
      !ast->data.AST_LET.binding ||
      ast->data.AST_LET.binding->tag != AST_IDENTIFIER ||
      !ast->data.AST_LET.expr ||
      ast->data.AST_LET.expr->tag != AST_APPLICATION) {
    return MIR_NO_VALUE;
  }

  Ast *app = mir_application_flatten_if_saturated(builder->program->arena,
                                                  ast->data.AST_LET.expr);
  if (!app || app->tag != AST_APPLICATION) {
    return MIR_NO_VALUE;
  }

  MirSymbol *generic =
      mir_resolve_ast_symbol(builder, app->data.AST_APPLICATION.function, ctx);
  if (!generic || generic->kind != MIR_SYMBOL_GENERIC_MODULE ||
      !generic->as.expr || generic->as.expr->tag != AST_MODULE) {
    return MIR_NO_VALUE;
  }

  const char *local_name = ast->data.AST_LET.binding->data.AST_IDENTIFIER.value;
  const char *module_name =
      mir_qualified_symbol_name(builder->program, ctx, local_name);
  Type *module_type = ast->data.AST_LET.binding->type
                          ? ast->data.AST_LET.binding->type
                          : mir_module_result_type(app->type);
  if (!module_type || module_type->kind != T_MODULE) {
    module_type = mir_module_result_type(generic->type);
  }
  if (!module_type || module_type->kind != T_MODULE) {
    return MIR_NO_VALUE;
  }

  MirModule *module =
      mir_program_add_module(builder->program, module_name, module_type,
                             generic->as.expr, ctx->current_module);
  if (!module) {
    return MIR_NO_VALUE;
  }

  MirSymbol *module_symbol =
      mir_symbol_new(mir_scope_arena(ctx), MIR_SYMBOL_MODULE, module_type,
                     generic->as.expr, ctx->current_module);
  if (!module_symbol) {
    return MIR_NO_VALUE;
  }
  module_symbol->as.module = module->id;
  if (!mir_bind_export_symbol(builder, ctx, local_name, module_symbol)) {
    return MIR_NO_VALUE;
  }

  ht module_table;
  MirStackFrame module_frame;
  // Inline modules share the REPL storage allocator with their parent.
  mir_stack_frame_init(builder->program->arena, &module_table, &module_frame,
                       ctx ? ctx->frame : NULL);
  MirCtx module_ctx = {
      .env = ctx->env,
      .frame = &module_frame,
      .current_module = module->id,
      .export_bindings = true,
  };

  ModuleTypeMeta *meta = mir_module_type_meta(generic->type);
  int arg_i = meta ? meta->num_type_params : 0;
  AstList *param = generic->as.expr->data.AST_LAMBDA.params;
  AstList *annotation = generic->as.expr->data.AST_LAMBDA.type_annotations;
  for (; param; param = param->next) {
    Ast *annotation_ast = annotation ? annotation->ast : NULL;
    if (annotation) {
      annotation = annotation->next;
    }
    if (mir_module_param_is_type(param->ast, annotation_ast)) {
      continue;
    }
    if (arg_i >= app->data.AST_APPLICATION.len) {
      return MIR_NO_VALUE;
    }
    if (!mir_bind_specialized_module_param(
            builder, ctx, &module_ctx, param->ast,
            app->data.AST_APPLICATION.args + arg_i)) {
      return MIR_NO_VALUE;
    }
    arg_i++;
  }

  MirFunction *init_fn =
      mir_build_module_init_fn(builder, module, generic->as.expr, &module_ctx);
  if (!init_fn || !mir_emit_call_to_fn(builder, init_fn, ast)) {
    return MIR_NO_VALUE;
  }

  return mir_const_void(builder, &t_void, ast);
}

static bool mir_is_specialized_module_binding_expr(MirBuilder *builder,
                                                   Ast *expr, MirCtx *ctx) {
  if (!builder || !builder->program || !expr || expr->tag != AST_APPLICATION) {
    return false;
  }

  Ast *app =
      mir_application_flatten_if_saturated(builder->program->arena, expr);
  if (!app || app->tag != AST_APPLICATION) {
    return false;
  }

  MirSymbol *generic =
      mir_resolve_ast_symbol(builder, app->data.AST_APPLICATION.function, ctx);
  return generic && generic->kind == MIR_SYMBOL_GENERIC_MODULE;
}

static MirValueId mir_module_binding_value(MirBuilder *builder, Ast *ast,
                                           MirCtx *ctx) {
  if (!builder || !builder->program || !ast || ast->tag != AST_LET || !ctx ||
      !ast->data.AST_LET.binding ||
      ast->data.AST_LET.binding->tag != AST_IDENTIFIER ||
      !ast->data.AST_LET.expr || ast->data.AST_LET.expr->tag != AST_MODULE) {
    return MIR_NO_VALUE;
  }

  Ast *binding = ast->data.AST_LET.binding;
  Ast *module_ast = ast->data.AST_LET.expr;
  const char *local_name = binding->data.AST_IDENTIFIER.value;

  if (module_ast->data.AST_LAMBDA.len > 0) {
    MirSymbol *symbol =
        mir_symbol_new(mir_scope_arena(ctx), MIR_SYMBOL_GENERIC_MODULE,
                       module_ast->type, module_ast, ctx->current_module);
    if (!symbol) {
      return MIR_NO_VALUE;
    }
    symbol->as.expr = module_ast;
    if (!mir_bind_export_symbol(builder, ctx, local_name, symbol)) {
      return MIR_NO_VALUE;
    }
    return mir_const_void(builder, &t_void, module_ast);
  }

  const char *module_name =
      mir_qualified_symbol_name(builder->program, ctx, local_name);
  MirModule *module =
      mir_program_add_module(builder->program, module_name, module_ast->type,
                             module_ast, ctx->current_module);
  if (!module) {
    return MIR_NO_VALUE;
  }
  module->init = builder->fn ? builder->fn->id : MIR_NO_FUNCTION;

  MirSymbol *symbol =
      mir_symbol_new(mir_scope_arena(ctx), MIR_SYMBOL_MODULE, module_ast->type,
                     module_ast, ctx->current_module);
  if (!symbol) {
    return MIR_NO_VALUE;
  }
  symbol->as.module = module->id;
  if (!mir_bind_export_symbol(builder, ctx, local_name, symbol)) {
    return MIR_NO_VALUE;
  }

  ht module_table;
  MirStackFrame module_frame;
  // Inline modules share the REPL storage allocator with their parent.
  mir_stack_frame_init(builder->program->arena, &module_table, &module_frame,
                       ctx ? ctx->frame : NULL);
  MirCtx module_ctx = {
      .env = ctx->env,
      .frame = &module_frame,
      .current_module = module->id,
      .export_bindings = true,
  };

  MirFunction *init_fn =
      mir_build_module_init_fn(builder, module, module_ast, &module_ctx);
  if (!init_fn || !mir_emit_call_to_fn(builder, init_fn, ast)) {
    return MIR_NO_VALUE;
  }

  return mir_const_void(builder, &t_void, module_ast);
}

static MirValueId mir_import_value(MirBuilder *builder, Ast *ast, MirCtx *ctx) {
  if (!builder || !builder->program || !ast || ast->tag != AST_IMPORT || !ctx ||
      !ast->data.AST_IMPORT.identifier) {
    return MIR_NO_VALUE;
  }

  const char *import_name = ast->data.AST_IMPORT.identifier;
  const char *import_path = ast->data.AST_IMPORT.fully_qualified_name;
  if (!import_path) {
    MirSymbol *symbol =
        mir_ctx_lookup_symbol(builder->program, ctx, import_name);
    if (symbol && symbol->kind == MIR_SYMBOL_MODULE) {
      MirModule *module =
          mir_program_get_module(builder->program, symbol->as.module);
      if (!module) {
        return MIR_NO_VALUE;
      }

      // Local opens expose existing exports without rerunning initialization.
      if (ast->data.AST_IMPORT.import_all) {
        hti it = ht_iterator(&module->exports);
        for (bool cont = ht_next(&it); cont; cont = ht_next(&it)) {
          MirSymbol *exported = it.value;
          MirSymbol *opened = mir_symbol_new(
              mir_scope_arena(ctx), exported->kind, exported->type,
              exported->origin, ctx->current_module);
          if (!opened) {
            return MIR_NO_VALUE;
          }
          *opened = *exported;
          if (opened->kind == MIR_SYMBOL_GLOBAL) {
            opened->global_value = MIR_NO_VALUE;
          }

          if (!mir_bind_export_symbol(builder, ctx, it.key, opened)) {
            return MIR_NO_VALUE;
          }
        }
      }
      return mir_const_void(builder, &t_void, ast);
    }
    return MIR_NO_VALUE;
  }

  YLCModule *imported = get_module(import_path);
  if (!imported) {
    return MIR_NO_VALUE;
  }
  if (!imported->ast || !imported->env) {
    imported = init_import(imported);
  }
  if (!imported || !imported->ast || imported->ast->tag != AST_MODULE) {
    return MIR_NO_VALUE;
  }

  const char *module_name =
      mir_qualified_symbol_name(builder->program, ctx, import_name);
  MirModule *module = mir_program_add_module(
      builder->program, module_name, ast->type ? ast->type : imported->type,
      imported->ast, ctx->current_module);
  if (!module) {
    return MIR_NO_VALUE;
  }
  module->path = mir_arena_strdup(builder->program->arena, import_path);

  MirSymbol *symbol =
      mir_symbol_new(mir_scope_arena(ctx), MIR_SYMBOL_MODULE, module->type,
                     imported->ast, ctx->current_module);
  if (!symbol) {
    return MIR_NO_VALUE;
  }
  symbol->as.module = module->id;
  if (import_path) {
    symbol->module_path = mir_scope_strdup(ctx, import_path);
  }

  if (!ast->data.AST_IMPORT.import_all &&
      !mir_bind_export_symbol(builder, ctx, import_name, symbol)) {
    return MIR_NO_VALUE;
  }

  ht module_table;
  MirStackFrame module_frame;
  // Imported expression exports need root durable slots for later REPL chunks.
  mir_stack_frame_init(builder->program->arena, &module_table, &module_frame,
                       ctx ? ctx->frame : NULL);
  MirCtx module_ctx = {
      .env = imported->env ? imported->env : ctx->env,
      .frame = &module_frame,
      .current_module = module->id,
      .export_bindings = true,
  };

  MirFunction *init_fn =
      mir_build_module_init_fn(builder, module, imported->ast, &module_ctx);
  if (!init_fn || !mir_emit_call_to_fn(builder, init_fn, ast)) {
    return MIR_NO_VALUE;
  }

  if (ast->data.AST_IMPORT.import_all) {
    hti it = ht_iterator(&module->exports);
    for (bool cont = ht_next(&it); cont; cont = ht_next(&it)) {
      MirSymbol *opened = mir_open_import_member_symbol(
          builder, ctx, it.key, it.value, import_path, import_name);
      if (!opened || !mir_bind_export_symbol(builder, ctx, it.key, opened)) {
        return MIR_NO_VALUE;
      }
    }
  }

  return mir_const_void(builder, &t_void, ast);
}

static MirValueId mir_let_value(MirBuilder *builder, Ast *ast, MirCtx *ctx) {
  Ast *expr = ast->data.AST_LET.expr;

  if (expr && expr->tag == AST_MODULE) {
    if (ylc_config.test_mode && mir_is_test_binding(ast)) {
      return mir_const_void(builder, &t_void, ast);
    }
    return mir_module_binding_value(builder, ast, ctx);
  } else if (expr && expr->tag == AST_APPLICATION) {
    MirValueId module_value =
        mir_specialized_module_binding_value(builder, ast, ctx);
    if (module_value != MIR_NO_VALUE) {
      return module_value;
    }
    return mir_expr(builder, expr, ctx);
  } else if (expr && expr->tag == AST_LAMBDA) {
    ObjString name = {0};
    const char *fn_name = NULL;
    const char *binding_name = NULL;
    if (get_let_binding_name(ast, &name) == 0) {
      binding_name =
          mir_arena_strndup(builder->program->arena, name.chars, name.length);
      fn_name = mir_scoped_function_name(builder, ctx, binding_name);
    } else {
      fn_name = mir_scoped_lambda_name(builder, ctx, expr);
    }
    return mir_lambda_value(builder, expr, ctx, fn_name, binding_name, true);
  } else if (expr && expr->tag == AST_EXTERN_FN) {
    ObjString name = {0};
    const char *fn_name = NULL;
    if (get_let_binding_name(ast, &name) == 0) {
      fn_name = mir_obj_name(builder->program->arena, name, "<extern>");
    }
    return mir_extern_fn_value(builder, expr, fn_name, ctx);
  } else if (expr) {
    return mir_expr(builder, expr, ctx);
  }

  return MIR_NO_VALUE;
}

static MirValueId mir_let(MirBuilder *builder, Ast *ast, MirCtx *ctx) {
  Ast *binding = ast->data.AST_LET.binding;
  Ast *expr = ast->data.AST_LET.expr;
  bool is_module_binding =
      expr && (expr->tag == AST_MODULE ||
               mir_is_specialized_module_binding_expr(builder, expr, ctx));

  if (ast->data.AST_LET.in_expr && ctx) {
    MIR_STACK_ALLOC_CTX_PUSH(cont_ctx, builder, ctx)
    cont_ctx.export_bindings = false;
    MirValueId value = mir_let_value(builder, ast, &cont_ctx);
    if (value == MIR_NO_VALUE) {
      mir_builder_set_unreachable_if_open(builder);
      return MIR_NO_VALUE;
    }
    if (is_module_binding) {
      return mir_expr(builder, ast->data.AST_LET.in_expr, &cont_ctx);
    }
    if (mir_current_binding_is_custom_symbol(&cont_ctx, binding)) {
      return mir_expr(builder, ast->data.AST_LET.in_expr, &cont_ctx);
    }
    if (!mir_bind_pattern(builder, &cont_ctx, binding, value,
                          expr ? expr->type : binding->type)) {
      mir_builder_set_unreachable_if_open(builder);
      return MIR_NO_VALUE;
    }
    return mir_expr(builder, ast->data.AST_LET.in_expr, &cont_ctx);
  }

  MirValueId value = mir_let_value(builder, ast, ctx);
  if (value == MIR_NO_VALUE) {
    mir_builder_set_unreachable_if_open(builder);
    return MIR_NO_VALUE;
  }
  if (is_module_binding) {
    return value;
  }
  if (expr && expr->tag == AST_EXTERN_FN) {
    if (!mir_export_fn_ref_binding(builder, ctx, binding, value, true)) {
      mir_builder_set_unreachable_if_open(builder);
      return MIR_NO_VALUE;
    }
  } else if (expr && expr->tag != AST_LAMBDA) {
    if (!mir_export_expr_binding(builder, ctx, binding, expr, value)) {
      mir_builder_set_unreachable_if_open(builder);
      return MIR_NO_VALUE;
    }
  }
  if (mir_current_binding_is_custom_symbol(ctx, binding)) {
    return value;
  }
  // A durable top-level global was just bound for this binding (the
  // export-expr path ran for a non-lambda value). Bind the program-local
  // value onto the SAME global symbol (symbol->as.value) rather than a
  // separate MIR_SYMBOL_VALUE, so the two coexist without clobbering:
  // same-input references resolve the value via mir_ctx_lookup_value
  // (generation-guarded), cross-input references fall through to the
  // global name via mir_symbol_to_value -> global_load. This mirrors
  // the old backend_llvm JISymbol, which carried both `val` and a
  // storage slot on one STYPE_TOP_LEVEL_VAR entry.
  bool durable_global_bound =
      expr != NULL && expr->tag != AST_LAMBDA && expr->tag != AST_EXTERN_FN &&
      expr->tag != AST_MODULE && mir_ctx_should_export(ctx, binding);
  // A durable top-level function was just bound via mir_bind_function_symbol
  // (MIR_SYMBOL_FUNCTION carrying the durable MirFunction *). Skip the
  // mir_bind_pattern value bind for it at top level, otherwise it would
  // clobber the durable FUNCTION symbol with a program-relative
  // MIR_SYMBOL_VALUE that's stale in the next input. Same-input
  // references resolve via mir_ctx_lookup_symbol -> mir_symbol_to_value
  // -> mir_fn_ref (the pointer). Closures are deferred (they keep the
  // value bind; cross-input closure use is a follow-up).
  bool durable_function_bound =
      expr != NULL && expr->tag == AST_LAMBDA && !is_closure(expr->type) &&
      mir_durable_arena(ctx) && mir_ctx_should_export(ctx, binding);
  bool exported_extern_function_bound = expr != NULL &&
                                        expr->tag == AST_EXTERN_FN &&
                                        mir_ctx_should_export(ctx, binding);
  if (!ast->data.AST_LET.in_expr) {
    if (durable_function_bound || exported_extern_function_bound) {
      // The function symbol is the binding; don't bind a program-local
      // MIR_SYMBOL_VALUE that would clobber it. For externs this also
      // prevents module functions from capturing a fn_ref value that only
      // exists in the module init function.
      return value;
    }
    if (durable_global_bound) {
      // The global was bound by mir_export_expr_binding; attach the
      // program-local value to it for same-input use.
      if (!mir_bind_pattern(builder, ctx, binding, value,
                            expr ? expr->type : binding->type)) {
        mir_builder_set_unreachable_if_open(builder);
        return MIR_NO_VALUE;
      }
    } else {
      if (!mir_bind_pattern(builder, ctx, binding, value,
                            expr ? expr->type : binding->type)) {
        mir_builder_set_unreachable_if_open(builder);
        return MIR_NO_VALUE;
      }
    }
    return value;
  }

  if (mir_current_binding_is_custom_symbol(ctx, binding)) {
    return mir_expr(builder, ast->data.AST_LET.in_expr, ctx);
  }
  if (!mir_bind_pattern(builder, ctx, binding, value,
                        expr ? expr->type : binding->type)) {
    mir_builder_set_unreachable_if_open(builder);
    return MIR_NO_VALUE;
  }
  return mir_expr(builder, ast->data.AST_LET.in_expr, ctx);
}

static MirValueId mir_symbol_to_value(MirBuilder *builder, Ast *origin,
                                      MirCtx *ctx, MirSymbol *symbol,
                                      Type *expected_type) {
  if (!builder || !builder->program || !symbol) {
    return MIR_NO_VALUE;
  }

  switch (symbol->kind) {
  case MIR_SYMBOL_VALUE:
    return symbol->as.value;
  case MIR_SYMBOL_FUNCTION: {
    MirFunction *fn = symbol->as.function;
    if (!fn) {
      return MIR_NO_VALUE;
    }
    Type *ref_type = expected_type ? expected_type : symbol->type;
    return mir_fn_ref(builder, ref_type, origin, fn);
  }
  case MIR_SYMBOL_EXTERN_FUNCTION: {
    MirFunction *fn = symbol->as.function;
    if (!fn) {
      return MIR_NO_VALUE;
    }
    // TODO: If an extern function is materialized as a first-class value and
    // its signature contains ABI-sensitive view types (Array/String), create
    // an internal-ABI wrapper here. Direct calls can lower to the C ABI at the
    // call site, but callbacks passed to map/fold/etc. must be called with the
    // normal MIR function ABI; the wrapper should pack/unpack at the C
    // boundary.
    Type *ref_type = expected_type ? expected_type : symbol->type;
    return mir_fn_ref(builder, ref_type, origin, fn);
  }
  case MIR_SYMBOL_GLOBAL: {
    Type *type = expected_type ? expected_type : symbol->type;
    return mir_global_load(builder, type, origin, symbol->as.global_name,
                           symbol->global_slot);
  }
  case MIR_SYMBOL_EXPR: {
    if (!symbol->as.expr || symbol->rematerializing) {
      return MIR_NO_VALUE;
    }

    ht expr_table;
    MirStackFrame expr_frame;
    mir_stack_frame_init(builder->program->arena, &expr_table, &expr_frame,
                         NULL);
    MirCtx expr_ctx = {
        .env = ctx ? ctx->env : builder->program->type_env,
        .frame = &expr_frame,
        .current_module = symbol->owner_module,
        .export_bindings = false,
    };
    symbol->rematerializing = true;
    MirValueId value = mir_expr(builder, symbol->as.expr, &expr_ctx);
    symbol->rematerializing = false;
    return value;
  }
  case MIR_SYMBOL_MODULE:
  case MIR_SYMBOL_GENERIC_MODULE:
  case MIR_SYMBOL_TYPE:
  case MIR_SYMBOL_CUSTOM:
    return MIR_NO_VALUE;
  }
  return MIR_NO_VALUE;
}

static bool mir_imported_member_symbol_current(MirProgram *program,
                                               MirSymbol *symbol) {
  if (!program || !symbol || symbol->generation != program->generation) {
    return false;
  }

  switch (symbol->kind) {
  case MIR_SYMBOL_FUNCTION:
  case MIR_SYMBOL_EXTERN_FUNCTION: {
    MirFunction *fn = symbol->as.function;
    return fn && fn->id < program->functions.len && program->functions.items &&
           program->functions.items[fn->id] == fn;
  }
  case MIR_SYMBOL_GLOBAL:
    return symbol->as.global_name != NULL;
  case MIR_SYMBOL_VALUE:
    return symbol->as.value != MIR_NO_VALUE;
  case MIR_SYMBOL_MODULE:
    return symbol->as.module != MIR_NO_MODULE &&
           symbol->as.module < program->modules.len;
  case MIR_SYMBOL_GENERIC_MODULE:
  case MIR_SYMBOL_EXPR:
  case MIR_SYMBOL_TYPE:
  case MIR_SYMBOL_CUSTOM:
    return true;
  }
  return false;
}

static void mir_uniquify_rematerialized_module_functions(MirBuilder *builder,
                                                         size_t first_fn,
                                                         MirFunction *init_fn) {
  if (!builder || !builder->program || !builder->program->arena) {
    return;
  }

  for (size_t i = first_fn; i < builder->program->functions.len; i++) {
    MirFunction *fn = builder->program->functions.items
                          ? builder->program->functions.items[i]
                          : NULL;
    if (!fn || fn == init_fn || fn->is_extern || !fn->name) {
      continue;
    }
    fn->name = mir_arena_printf(builder->program->arena, "%s.repl.%u.%zu",
                                fn->name, builder->program->generation, i);
  }
}

static MirSymbol *mir_materialize_imported_module_symbol(MirBuilder *builder,
                                                         MirCtx *ctx,
                                                         const char *name,
                                                         MirSymbol *symbol) {
  if (!builder || !builder->program || !symbol ||
      symbol->kind != MIR_SYMBOL_MODULE || !symbol->module_path ||
      symbol->module_member_name) {
    return symbol;
  }

  if (symbol->generation == builder->program->generation &&
      symbol->as.module != MIR_NO_MODULE &&
      symbol->as.module < builder->program->modules.len) {
    return symbol;
  }

  // Decoded imports already own their exports; later references only rebind IDs.
  MirModule *cached = mir_program_find_compiled_module_by_path(
      builder->program, symbol->module_path);
  if (cached) {
    symbol->as.module = cached->id;
    symbol->type = cached->type;
    symbol->generation = builder->program->generation;
    return symbol;
  }

  YLCModule *imported = get_module(symbol->module_path);
  if (!imported) {
    return symbol;
  }
  if (!imported->ast || !imported->env) {
    imported = init_import(imported);
  }
  if (!imported || !imported->ast || imported->ast->tag != AST_MODULE) {
    return symbol;
  }

  const char *module_name =
      mir_qualified_symbol_name(builder->program, ctx, name);
  MirModule *module = mir_program_add_module(
      builder->program, module_name,
      symbol->type ? symbol->type : imported->type, imported->ast,
      ctx ? ctx->current_module : builder->program->root_module);
  if (!module) {
    return symbol;
  }
  module->path = mir_arena_strdup(builder->program->arena, symbol->module_path);

  symbol->as.module = module->id;
  symbol->type = module->type;
  symbol->origin = imported->ast;
  symbol->owner_module =
      ctx ? ctx->current_module : builder->program->root_module;
  symbol->generation = builder->program->generation;

  ht module_table;
  MirStackFrame module_frame;
  // Imported expression exports need root durable slots for later REPL chunks.
  mir_stack_frame_init(builder->program->arena, &module_table, &module_frame,
                       ctx ? ctx->frame : NULL);
  MirCtx module_ctx = {
      .env = imported->env ? imported->env
                           : (ctx ? ctx->env : builder->program->type_env),
      .frame = &module_frame,
      .current_module = module->id,
      .export_bindings = true,
  };
  size_t first_module_fn = builder->program->functions.len;
  MirFunction *init_fn =
      mir_build_module_init_fn(builder, module, imported->ast, &module_ctx);
  if (init_fn) {
    init_fn->name = mir_arena_printf(
        builder->program->arena, "$%s_module_init.repl.%u",
        module->name ? module->name : "module", builder->program->generation);

    mir_uniquify_rematerialized_module_functions(builder, first_module_fn,
                                                 init_fn);

    mir_emit_call_to_fn(builder, init_fn, imported->ast);
  }
  return symbol;
}

static MirSymbol *mir_materialize_opened_import_member_symbol(
    MirBuilder *builder, MirCtx *ctx, const char *name, MirSymbol *symbol) {
  if (!builder || !builder->program || !symbol || !symbol->module_path ||
      !symbol->module_member_name) {
    return symbol;
  }

  if (mir_imported_member_symbol_current(builder->program, symbol)) {
    return symbol;
  }

  MirModule *cached = mir_program_find_compiled_module_by_path(
      builder->program, symbol->module_path);
  if (cached) {
    MirSymbol *member = ht_get(&cached->exports, symbol->module_member_name);
    if (member) {
      const char *path = symbol->module_path;
      const char *name = symbol->module_member_name;
      const char *alias = symbol->module_import_name;
      *symbol = *member;
      symbol->generation = builder->program->generation;
      symbol->module_path = path;
      symbol->module_member_name = name;
      symbol->module_import_name = alias;
      return symbol;
    }
  }

  YLCModule *imported = get_module(symbol->module_path);
  if (!imported) {
    return symbol;
  }
  if (!imported->ast || !imported->env) {
    imported = init_import(imported);
  }
  if (!imported || !imported->ast || imported->ast->tag != AST_MODULE) {
    return symbol;
  }

  const char *module_name =
      symbol->module_import_name
          ? mir_arena_strdup(builder->program->arena,
                             symbol->module_import_name)
          : mir_import_name_from_path(builder->program->arena,
                                      symbol->module_path);
  if (!module_name) {
    module_name = mir_arena_strdup(builder->program->arena, name);
  }

  MirModule *module = mir_program_add_module(
      builder->program, module_name,
      imported->type ? imported->type : imported->ast->type, imported->ast,
      ctx ? ctx->current_module : builder->program->root_module);
  if (!module) {
    return symbol;
  }
  module->path = mir_arena_strdup(builder->program->arena, symbol->module_path);

  ht module_table;
  MirStackFrame module_frame;
  // Imported expression exports need root durable slots for later REPL chunks.
  mir_stack_frame_init(builder->program->arena, &module_table, &module_frame,
                       ctx ? ctx->frame : NULL);
  MirCtx module_ctx = {
      .env = imported->env ? imported->env
                           : (ctx ? ctx->env : builder->program->type_env),
      .frame = &module_frame,
      .current_module = module->id,
      .export_bindings = true,
  };

  size_t first_module_fn = builder->program->functions.len;
  MirFunction *init_fn =
      mir_build_module_init_fn(builder, module, imported->ast, &module_ctx);
  if (init_fn) {
    init_fn->name = mir_arena_printf(
        builder->program->arena, "$%s_module_init.repl.%u",
        module->name ? module->name : "module", builder->program->generation);
    mir_uniquify_rematerialized_module_functions(builder, first_module_fn,
                                                 init_fn);
    mir_emit_call_to_fn(builder, init_fn, imported->ast);
  }

  MirSymbol *member = mir_module_lookup_symbol(
      builder->program, module->id, symbol->module_member_name, false);
  if (!member) {
    return symbol;
  }

  const char *module_path = symbol->module_path;
  const char *member_name = symbol->module_member_name;
  const char *import_name = symbol->module_import_name;
  *symbol = *member;
  symbol->module_path = module_path;
  symbol->module_member_name = member_name;
  symbol->module_import_name = import_name;
  symbol->generation = builder->program->generation;
  return symbol;
}

MirSymbol *mir_resolve_ast_symbol(MirBuilder *builder, Ast *ast, MirCtx *ctx) {
  if (!builder || !builder->program || !ast) {
    return NULL;
  }

  if (ast->tag == AST_IDENTIFIER) {
    const char *name = ast->data.AST_IDENTIFIER.value;
    MirSymbol *symbol = mir_ctx_lookup_symbol(builder->program, ctx, name);
    symbol = mir_materialize_imported_module_symbol(builder, ctx, name, symbol);
    return mir_materialize_opened_import_member_symbol(builder, ctx, name,
                                                       symbol);
  }

  if (ast->tag == AST_RECORD_ACCESS && ast->data.AST_RECORD_ACCESS.member &&
      ast->data.AST_RECORD_ACCESS.member->tag == AST_IDENTIFIER) {
    MirSymbol *record = mir_resolve_ast_symbol(
        builder, ast->data.AST_RECORD_ACCESS.record, ctx);
    if (!record || record->kind != MIR_SYMBOL_MODULE) {
      return NULL;
    }
    return mir_module_lookup_symbol(
        builder->program, record->as.module,
        ast->data.AST_RECORD_ACCESS.member->data.AST_IDENTIFIER.value, false);
  }

  return NULL;
}

static MirValueId mir_constructor_value(MirBuilder *builder, Ast *ast) {
  Type *type = ast->type;
  if (!type || type->kind != T_FN) {
    return MIR_NO_VALUE;
  }

  const char *name = ast->data.AST_IDENTIFIER.value;
  Type *result_type = fn_return_type(type);
  int index = -1;
  Type *constructor = mir_sum_constructor_by_name(result_type, name, &index);
  if (!constructor || constructor->kind != T_CONS ||
      is_list_type(result_type) ||
      constructor->data.T_CONS.num_args != (int)mir_fn_param_count(type)) {
    return MIR_NO_VALUE;
  }

  // A constructor reference is a function that wraps its payload arguments.
  MirArena *arena = builder->fn->arena;
  const char *wrapper_name = mir_arena_printf(
      arena, "constructor.%s.%zu", name, builder->program->functions.len);
  MirFunction *wrapper = mir_program_add_function_arena(
      builder->program, wrapper_name, type, ast, arena);
  MirBlock *entry = wrapper ? mir_function_add_block(wrapper, "entry") : NULL;
  if (!entry) {
    return MIR_NO_VALUE;
  }

  MirBuilder body;
  mir_builder_init(&body, builder->program, wrapper);
  mir_builder_position_at_end(&body, entry);
  MirValueIdVec fields = {0};
  Type *cursor = type;
  for (int i = 0; i < constructor->data.T_CONS.num_args; i++) {
    MirValueId param = mir_function_add_param(
        wrapper, mir_arena_printf(arena, "arg%d", i), cursor->data.T_FN.from,
        ast);
    mir_value_id_vec_push(arena, &fields, param);
    cursor = cursor->data.T_FN.to;
  }
  MirValueId result = mir_variant(&body, result_type, ast, constructor, index,
                                   name, fields);
  mir_builder_set_return(&body, result);
  return mir_fn_ref(builder, type, ast, wrapper);
}

static MirValueId mir_identifier(MirBuilder *builder, Ast *ast, MirCtx *ctx) {
  MirValueId value = MIR_NO_VALUE;

  if (ast && ast->tag == AST_IDENTIFIER &&
      mir_ctx_lookup_value(ctx, ast->data.AST_IDENTIFIER.value, &value)) {
    return value;
  }

  if (ast && ast->tag == AST_IDENTIFIER) {
    MirSymbol *symbol = mir_resolve_ast_symbol(builder, ast, ctx);
    MirValueId symbol_value =
        mir_symbol_to_value(builder, ast, ctx, symbol, ast->type);
    if (symbol_value != MIR_NO_VALUE) {
      return symbol_value;
    }

    MirFunction *fn = mir_program_find_scoped_function(
        builder ? builder->program : NULL, builder ? builder->fn : NULL,
        ast->data.AST_IDENTIFIER.value);
    if (fn) {
      return mir_fn_ref(builder, ast->type, ast, fn);
    }

    fn = mir_program_find_function_by_name(builder ? builder->program : NULL,
                                           ast->data.AST_IDENTIFIER.value);
    if (fn) {
      return mir_fn_ref(builder, ast->type, ast, fn);
    }

    MirValueId constructor = mir_constructor_value(builder, ast);
    if (constructor != MIR_NO_VALUE) {
      return constructor;
    }

    MirBuiltinSymbol *builtin = mir_program_lookup_builtin(
        builder ? builder->program : NULL, ast->data.AST_IDENTIFIER.value);
    MirFunction *builtin_fn = mir_materialize_builtin_function(
        builder ? builder->program : NULL, builtin, ast);
    if (builtin_fn) {
      Type *fn_ref_type = ast->type ? ast->type : builtin_fn->type;
      return mir_fn_ref(builder, fn_ref_type, ast, builtin_fn);
    }

    constructor = mir_constructor_call(
        builder, ast, ast->type, ast->data.AST_IDENTIFIER.value, NULL, 0, ctx);
    if (constructor != MIR_NO_VALUE) {
      return constructor;
    }

    mir_builder_error_at(builder, ast, "unresolved identifier `%s`",
                         ast->data.AST_IDENTIFIER.value);
  }

  return MIR_NO_VALUE;
}

static MirValueId mir_record_access(MirBuilder *builder, Ast *ast,
                                    MirCtx *ctx) {
  if (!builder || !builder->fn || !ast || ast->tag != AST_RECORD_ACCESS ||
      !ast->data.AST_RECORD_ACCESS.record ||
      !ast->data.AST_RECORD_ACCESS.member) {
    return MIR_NO_VALUE;
  }

  bool positional = ast->data.AST_RECORD_ACCESS.member->tag == AST_INT;
  if (!positional &&
      ast->data.AST_RECORD_ACCESS.member->tag != AST_IDENTIFIER) {
    return MIR_NO_VALUE;
  }

  const char *member_name = NULL;
  if (!positional) {
    MirSymbol *member = mir_resolve_ast_symbol(builder, ast, ctx);
    MirValueId member_value =
        mir_symbol_to_value(builder, ast, ctx, member, ast->type);
    if (member_value != MIR_NO_VALUE) {
      return member_value;
    }

    member_name = ast->data.AST_RECORD_ACCESS.member->data.AST_IDENTIFIER.value;
    MirValueId constructor = mir_constructor_call(builder, ast, ast->type,
                                                  member_name, NULL, 0, ctx);
    if (constructor != MIR_NO_VALUE) {
      return constructor;
    }
  }

  Ast *record = ast->data.AST_RECORD_ACCESS.record;
  MirValueId record_value = mir_expr(builder, record, ctx);
  if (record_value == MIR_NO_VALUE) {
    return MIR_NO_VALUE;
  }

  Type *record_type = record->type;
  Type *value_type = mir_function_value_type(builder->fn, record_value);
  Type *record_view = mir_record_access_type_view(record_type);
  Type *value_view = mir_record_access_type_view(value_type);
  if (value_view && value_view->kind == T_CONS &&
      (!record_view || record_view->kind != T_CONS ||
       is_generic(record_view))) {
    record_view = value_view;
  }
  if (!record_view || record_view->kind != T_CONS) {
    if (ast->type && (positional || member_name) &&
        (!record_view || is_generic(record_view))) {
      size_t unresolved_index = ast->data.AST_RECORD_ACCESS.index >= 0
                                    ? (size_t)ast->data.AST_RECORD_ACCESS.index
                                    : 0;
      return mir_extract_field(builder, ast->type, ast, record_value,
                               unresolved_index, member_name);
    }
    return MIR_NO_VALUE;
  }

  if (positional) {
    size_t member_index = (size_t)ast->data.AST_RECORD_ACCESS.index;
    if (member_index >= (size_t)record_view->data.T_CONS.num_args) {
      return MIR_NO_VALUE;
    }

    Type *member_type = ast->type;
    if ((!member_type || is_generic(member_type)) &&
        record_view->data.T_CONS.args) {
      member_type = record_view->data.T_CONS.args[member_index];
    }
    return mir_extract_field(builder, member_type, ast, record_value,
                             member_index, NULL);
  }

  bool has_named_fields = record_view->data.T_CONS.names != NULL;
  int member_index = get_struct_member_idx(member_name, record_view);
  if (member_index < 0 && !has_named_fields && !is_generic(record_view)) {
    member_index = ast->data.AST_RECORD_ACCESS.index;
  }
  if (member_index < 0 || member_index >= record_view->data.T_CONS.num_args) {
    return MIR_NO_VALUE;
  }

  Type *member_type = ast->type;
  if ((!member_type || is_generic(member_type)) &&
      record_view->data.T_CONS.args) {
    member_type = record_view->data.T_CONS.args[member_index];
  }
  return mir_extract_field(builder, member_type, ast, record_value,
                           (size_t)member_index, member_name);
}

static MirValueId mir_tuple_expr(MirBuilder *builder, Ast *ast, MirCtx *ctx) {
  if (!builder || !builder->fn || !ast || ast->tag != AST_TUPLE) {
    return MIR_NO_VALUE;
  }

  MirArena *arena = builder->fn->arena;
  MirValueIdVec items = {0};
  for (size_t i = 0; i < ast->data.AST_LIST.len; i++) {
    Ast *item = ast->data.AST_LIST.items + i;
    if (item->tag == AST_SPREAD_OP) {
      return MIR_NO_VALUE;
    }
    MirValueId item_value = mir_expr(builder, item, ctx);
    if (item_value == MIR_NO_VALUE) {
      return MIR_NO_VALUE;
    }
    mir_value_id_vec_push(arena, &items, item_value);
  }

  return mir_tuple(builder, ast->type, ast, items);
}

static MirValueId mir_list_expr(MirBuilder *builder, Ast *ast, MirCtx *ctx) {
  if (!builder || !builder->fn || !ast || !is_list_type(ast->type)) {
    return MIR_NO_VALUE;
  }

  if (ast->tag == AST_EMPTY_CONTAINER) {
    return mir_list_empty(builder, ast->type, ast);
  }
  if (ast->tag != AST_LIST) {
    return MIR_NO_VALUE;
  }

  MirArena *arena = builder->fn->arena;
  MirValueIdVec items = {0};
  for (size_t i = 0; i < ast->data.AST_LIST.len; i++) {
    Ast *item = ast->data.AST_LIST.items + i;
    MirValueId item_value = mir_expr(builder, item, ctx);
    if (item_value == MIR_NO_VALUE) {
      return MIR_NO_VALUE;
    }
    mir_value_id_vec_push(arena, &items, item_value);
  }

  MirValueId list = mir_list_empty(builder, ast->type, ast);
  for (size_t i = items.len; i > 0; i--) {
    list = mir_list_cons(builder, ast->type, ast, items.items[i - 1], list);
    if (list == MIR_NO_VALUE) {
      return MIR_NO_VALUE;
    }
  }
  return list;
}

static MirValueId mir_array_expr(MirBuilder *builder, Ast *ast, MirCtx *ctx) {
  if (!builder || !builder->fn || !ast || ast->tag != AST_ARRAY ||
      !is_array_type(ast->type)) {
    return MIR_NO_VALUE;
  }

  MirArena *arena = builder->fn->arena;
  MirValueIdVec items = {0};
  for (size_t i = 0; i < ast->data.AST_LIST.len; i++) {
    Ast *item = ast->data.AST_LIST.items + i;
    MirValueId item_value = mir_expr(builder, item, ctx);
    if (item_value == MIR_NO_VALUE) {
      return MIR_NO_VALUE;
    }
    mir_value_id_vec_push(arena, &items, item_value);
  }

  return mir_array_literal(builder, ast->type, ast, items);
}

static Ast *mir_sum_constructor_head(Ast *pattern) {
  if (!pattern) {
    return NULL;
  }

  if (pattern->tag == AST_MATCH_GUARD_CLAUSE) {
    pattern = pattern->data.AST_MATCH_GUARD_CLAUSE.test_expr;
  }

  while (pattern && pattern->tag == AST_APPLICATION) {
    Ast *fn = pattern->data.AST_APPLICATION.function;
    if (!fn) {
      return NULL;
    }
    if (fn->tag == AST_IDENTIFIER) {
      return fn;
    }
    if (fn->tag == AST_RECORD_ACCESS) {
      Ast *id = fn;
      while (id->tag == AST_RECORD_ACCESS) {
        id = id->data.AST_RECORD_ACCESS.member;
      }
      return id;
    }
    pattern = fn;
  }

  if (pattern->tag == AST_IDENTIFIER) {
    return pattern;
  }
  if (pattern->tag == AST_RECORD_ACCESS) {
    Ast *id = pattern;
    while (id->tag == AST_RECORD_ACCESS) {
      id = id->data.AST_RECORD_ACCESS.member;
    }
    return id;
  }
  return NULL;
}

static Type *mir_resolve_sum_constructor(Type *sum_type, Ast *pattern,
                                         int *idx) {
  if (idx) {
    *idx = -1;
  }
  if (!sum_type || sum_type->kind != T_SUM || !pattern) {
    return NULL;
  }

  if (pattern->tag == AST_MATCH_GUARD_CLAUSE) {
    pattern = pattern->data.AST_MATCH_GUARD_CLAUSE.test_expr;
  }

  if (pattern->tag == AST_LIST && pattern->data.AST_LIST.len == 0) {
    for (int i = 0; i < sum_type->data.T_CONS.num_args; i++) {
      Type *mem = sum_type->data.T_CONS.args[i];
      if (mem && mem->kind == T_CONS &&
          CHARS_EQ(mem->data.T_CONS.name, TYPE_NAME_EMPTY_LIST)) {
        if (idx) {
          *idx = i;
        }
        return mem;
      }
    }
    return NULL;
  }

  Ast *head = mir_sum_constructor_head(pattern);
  return head ? extract_member_from_sum_type_idx(sum_type, head, idx) : NULL;
}

static const char *mir_constructor_name(Type *constructor_type) {
  if (!constructor_type ||
      !(constructor_type->kind == T_CONS || constructor_type->kind == T_SUM)) {
    return "<constructor>";
  }
  return constructor_type->data.T_CONS.name ? constructor_type->data.T_CONS.name
                                            : "<constructor>";
}

static MirValueId mir_eq_for_type(MirBuilder *builder, Ast *origin, Type *type,
                                  MirValueId lhs, MirValueId rhs) {
  if (!type) {
    return MIR_NO_VALUE;
  }

  // Reuse string equality instead of comparing buffer addresses.
  if (is_string_type(type)) {
    MirBuiltinSymbol *eq = mir_program_lookup_builtin(builder->program, "==");
    if (!eq) {
      return MIR_NO_VALUE;
    }
    MirInstr call = mir_make_instr(MIR_CALL, &t_bool, origin);
    Type *signature = type_fn(type, type_fn(type, &t_bool));
    mir_emit_call_init(&call, MIR_NO_VALUE, eq, signature);
    mir_call_push_operand(builder->program->arena, &call, lhs,
                          MIR_OPERAND_USE_BORROW);
    mir_call_push_operand(builder->program->arena, &call, rhs,
                          MIR_OPERAND_USE_BORROW);
    mir_call_apply_callee_summary(builder, &call);
    return mir_builder_append_instr(builder, call);
  }

  switch (type->kind) {
  case T_INT:
    return mir_ieq(builder, origin, lhs, rhs);
  case T_UINT64:
    return mir_ueq(builder, origin, lhs, rhs);
  case T_NUM:
    return mir_feq(builder, origin, lhs, rhs);
  case T_CHAR:
    return mir_ceq(builder, origin, lhs, rhs);
  case T_BOOL:
    return mir_beq(builder, origin, lhs, rhs);
  default:
    return MIR_NO_VALUE;
  }
}

static bool mir_lower_tuple_pattern_to_cfg(MirBuilder *builder, MirCtx *ctx,
                                           Ast *pattern, MirValueId value,
                                           Type *value_type, size_t index,
                                           MirBlockId success_block,
                                           MirBlockId fail_block) {
  if (!builder || !pattern || pattern->tag != AST_TUPLE) {
    return false;
  }
  if (index >= pattern->data.AST_LIST.len) {
    mir_builder_set_br(builder, success_block);
    return true;
  }

  Ast *item = pattern->data.AST_LIST.items + index;
  Type *item_type = mir_tuple_field_type(value_type, index);
  if (!item_type) {
    item_type = item->type;
  }
  MirValueId item_value = mir_tuple_get(builder, item_type, item, value, index);
  if (item_value == MIR_NO_VALUE) {
    return false;
  }

  MirBlockId next_success = success_block;
  MirBlock *next_block = NULL;
  if (index + 1 < pattern->data.AST_LIST.len) {
    next_block = mir_function_add_block(
        builder->fn, mir_arena_printf(builder->fn->arena, "match.tuple.%u.%zu",
                                      builder->block->id, index + 1));
    if (!next_block) {
      return false;
    }
    next_success = next_block->id;
  }

  if (!mir_lower_pattern_to_cfg(builder, ctx, item, item_value, item_type,
                                next_success, fail_block)) {
    return false;
  }

  if (next_block) {
    mir_builder_position_at_end(builder, next_block);
    return mir_lower_tuple_pattern_to_cfg(builder, ctx, pattern, value,
                                          value_type, index + 1, success_block,
                                          fail_block);
  }

  return true;
}

static bool mir_is_list_cons_pattern(Ast *pattern) {
  if (!pattern || pattern->tag != AST_APPLICATION ||
      pattern->data.AST_APPLICATION.len != 2 ||
      !pattern->data.AST_APPLICATION.function ||
      pattern->data.AST_APPLICATION.function->tag != AST_IDENTIFIER) {
    return false;
  }

  const char *name =
      pattern->data.AST_APPLICATION.function->data.AST_IDENTIFIER.value;
  return name && CHARS_EQ(name, TYPE_NAME_OP_LIST_PREPEND);
}

static bool mir_lower_list_cons_pattern_to_cfg(
    MirBuilder *builder, MirCtx *ctx, Ast *pattern, MirValueId value,
    Type *value_type, Ast *head_pattern, Ast *tail_pattern,
    MirBlockId success_block, MirBlockId fail_block) {
  if (!builder || !ctx || !pattern || value == MIR_NO_VALUE ||
      !is_list_type(value_type) || !head_pattern || !tail_pattern) {
    return false;
  }

  MirValueId is_empty = mir_list_is_empty(builder, pattern, value);
  if (is_empty == MIR_NO_VALUE) {
    return false;
  }

  MirBlock *cons_block = mir_function_add_block(
      builder->fn, mir_arena_printf(builder->fn->arena, "match.list_cons.bb%u",
                                    builder->block ? builder->block->id : 0));
  MirBlock *tail_block = mir_function_add_block(
      builder->fn, mir_arena_printf(builder->fn->arena, "match.list_tail.bb%u",
                                    builder->block ? builder->block->id : 0));
  if (!cons_block || !tail_block) {
    return false;
  }

  mir_builder_set_cond(builder, is_empty, fail_block, cons_block->id);
  mir_builder_position_at_end(builder, cons_block);

  Type *head_type = type_of_list(value_type);
  if (!head_type) {
    head_type = head_pattern->type;
  }
  MirValueId head = mir_list_head(builder, head_type, head_pattern, value);
  MirValueId tail = mir_list_tail(builder, value_type, tail_pattern, value);
  if (head == MIR_NO_VALUE || tail == MIR_NO_VALUE) {
    return false;
  }

  if (!mir_lower_pattern_to_cfg(builder, ctx, head_pattern, head, head_type,
                                tail_block->id, fail_block)) {
    return false;
  }

  mir_builder_position_at_end(builder, tail_block);
  return mir_lower_pattern_to_cfg(builder, ctx, tail_pattern, tail, value_type,
                                  success_block, fail_block);
}

static bool mir_lower_list_literal_pattern_to_cfg(
    MirBuilder *builder, MirCtx *ctx, Ast *pattern, MirValueId value,
    Type *value_type, size_t index, MirBlockId success_block,
    MirBlockId fail_block) {
  if (!builder || !ctx || !pattern || pattern->tag != AST_LIST ||
      !is_list_type(value_type)) {
    return false;
  }

  if (index >= pattern->data.AST_LIST.len) {
    MirValueId is_empty = mir_list_is_empty(builder, pattern, value);
    if (is_empty == MIR_NO_VALUE) {
      return false;
    }
    mir_builder_set_cond(builder, is_empty, success_block, fail_block);
    return true;
  }

  Ast *head_pattern = pattern->data.AST_LIST.items + index;
  MirValueId is_empty = mir_list_is_empty(builder, head_pattern, value);
  if (is_empty == MIR_NO_VALUE) {
    return false;
  }

  MirBlock *cons_block = mir_function_add_block(
      builder->fn,
      mir_arena_printf(builder->fn->arena, "match.list_item.bb%u.%zu",
                       builder->block ? builder->block->id : 0, index));
  MirBlock *tail_block = mir_function_add_block(
      builder->fn,
      mir_arena_printf(builder->fn->arena, "match.list_next.bb%u.%zu",
                       builder->block ? builder->block->id : 0, index));
  if (!cons_block || !tail_block) {
    return false;
  }

  mir_builder_set_cond(builder, is_empty, fail_block, cons_block->id);
  mir_builder_position_at_end(builder, cons_block);

  Type *head_type = type_of_list(value_type);
  if (!head_type) {
    head_type = head_pattern->type;
  }
  MirValueId head = mir_list_head(builder, head_type, head_pattern, value);
  MirValueId tail = mir_list_tail(builder, value_type, pattern, value);
  if (head == MIR_NO_VALUE || tail == MIR_NO_VALUE) {
    return false;
  }

  if (!mir_lower_pattern_to_cfg(builder, ctx, head_pattern, head, head_type,
                                tail_block->id, fail_block)) {
    return false;
  }

  mir_builder_position_at_end(builder, tail_block);
  return mir_lower_list_literal_pattern_to_cfg(builder, ctx, pattern, tail,
                                               value_type, index + 1,
                                               success_block, fail_block);
}

static MirValueId mir_pattern_array_size(MirBuilder *builder, Ast *origin,
                                         MirValueId array) {
  if (!builder || array == MIR_NO_VALUE) {
    return MIR_NO_VALUE;
  }

  return mir_tuple_get(builder, &t_int, origin, array, 0);
}

static MirValueId mir_pattern_array_at(MirBuilder *builder, Type *type,
                                       Ast *origin, MirValueId array,
                                       MirValueId index) {
  if (!builder || !type || array == MIR_NO_VALUE || index == MIR_NO_VALUE) {
    return MIR_NO_VALUE;
  }

  Type *array_type = mir_function_value_type(builder->fn, array);
  if (!array_type || !is_array_type(array_type) ||
      !array_type->data.T_CONS.args || array_type->data.T_CONS.num_args < 1) {
    return MIR_NO_VALUE;
  }

  Type *ptr_type = ptr_of_type(array_type->data.T_CONS.args[0]);
  MirValueId data_ptr = mir_tuple_get(builder, ptr_type, origin, array, 2);
  MirValueId element_ptr =
      mir_ptr_offset(builder, ptr_type, origin, data_ptr, index);
  return mir_ptr_load(builder, type, origin, element_ptr);
}

static bool mir_lower_array_pattern_items_to_cfg(
    MirBuilder *builder, MirCtx *ctx, Ast *pattern, MirValueId value,
    Type *element_type, size_t index, MirBlockId success_block,
    MirBlockId fail_block) {
  if (!builder || !ctx || !pattern || pattern->tag != AST_ARRAY ||
      value == MIR_NO_VALUE || !element_type) {
    return false;
  }

  if (index >= pattern->data.AST_LIST.len) {
    mir_builder_set_br(builder, success_block);
    return true;
  }

  Ast *item = pattern->data.AST_LIST.items + index;
  MirValueId index_value = mir_const_int(builder, &t_int, item, (int)index);
  MirValueId item_value =
      mir_pattern_array_at(builder, element_type, item, value, index_value);
  if (item_value == MIR_NO_VALUE) {
    return false;
  }

  MirBlockId next_success = success_block;
  MirBlock *next_block = NULL;
  if (index + 1 < pattern->data.AST_LIST.len) {
    next_block = mir_function_add_block(
        builder->fn,
        mir_arena_printf(builder->fn->arena, "match.array.%u.%zu",
                         builder->block ? builder->block->id : 0, index + 1));
    if (!next_block) {
      return false;
    }
    next_success = next_block->id;
  }

  if (!mir_lower_pattern_to_cfg(builder, ctx, item, item_value, element_type,
                                next_success, fail_block)) {
    return false;
  }

  if (next_block) {
    mir_builder_position_at_end(builder, next_block);
    return mir_lower_array_pattern_items_to_cfg(builder, ctx, pattern, value,
                                                element_type, index + 1,
                                                success_block, fail_block);
  }

  return true;
}

static bool mir_lower_array_pattern_to_cfg(MirBuilder *builder, MirCtx *ctx,
                                           Ast *pattern, MirValueId value,
                                           Type *value_type,
                                           MirBlockId success_block,
                                           MirBlockId fail_block) {
  if (!builder || !ctx || !pattern || pattern->tag != AST_ARRAY ||
      value == MIR_NO_VALUE || !value_type || !is_array_type(value_type) ||
      !value_type->data.T_CONS.args || value_type->data.T_CONS.num_args < 1) {
    return false;
  }

  MirValueId actual_size = mir_pattern_array_size(builder, pattern, value);
  MirValueId expected_size =
      mir_const_int(builder, &t_int, pattern, (int)pattern->data.AST_LIST.len);
  MirValueId size_matches =
      mir_ieq(builder, pattern, actual_size, expected_size);
  if (size_matches == MIR_NO_VALUE) {
    return false;
  }

  if (pattern->data.AST_LIST.len == 0) {
    mir_builder_set_cond(builder, size_matches, success_block, fail_block);
    return true;
  }

  MirBlock *items_block = mir_function_add_block(
      builder->fn, mir_arena_printf(builder->fn->arena, "match.array.bb%u",
                                    builder->block ? builder->block->id : 0));
  if (!items_block) {
    return false;
  }

  mir_builder_set_cond(builder, size_matches, items_block->id, fail_block);
  mir_builder_position_at_end(builder, items_block);
  return mir_lower_array_pattern_items_to_cfg(builder, ctx, pattern, value,
                                              value_type->data.T_CONS.args[0],
                                              0, success_block, fail_block);
}

static bool mir_lower_constructor_pattern_to_cfg(
    MirBuilder *builder, MirCtx *ctx, Ast *pattern, MirValueId value,
    Type *value_type, Type *constructor_type, int constructor_index,
    MirBlockId success_block, MirBlockId fail_block) {
  if (!builder || !ctx || !pattern || !constructor_type ||
      constructor_index < 0) {
    return false;
  }

  const char *constructor_name = mir_constructor_name(constructor_type);
  MirValueId tag = mir_variant_tag(builder, pattern, value);
  MirValueId tags_match =
      mir_tag_eq(builder, pattern, tag, constructor_index, constructor_name);
  if (tags_match == MIR_NO_VALUE) {
    return false;
  }

  if (pattern->tag != AST_APPLICATION) {
    mir_builder_set_cond(builder, tags_match, success_block, fail_block);
    return true;
  }

  if (pattern->data.AST_APPLICATION.len == 0) {
    mir_builder_set_cond(builder, tags_match, success_block, fail_block);
    return true;
  }

  MirBlock *payload_block = mir_function_add_block(
      builder->fn, mir_arena_printf(builder->fn->arena, "match.payload.bb%u",
                                    builder->block ? builder->block->id : 0));
  if (!payload_block) {
    return false;
  }
  mir_builder_set_cond(builder, tags_match, payload_block->id, fail_block);

  mir_builder_position_at_end(builder, payload_block);
  MirValueId payload =
      mir_variant_payload(builder, pattern, value, constructor_type,
                          constructor_index, constructor_name);
  if (payload == MIR_NO_VALUE) {
    return false;
  }

  MirBlockId next_success = success_block;
  for (size_t i = pattern->data.AST_APPLICATION.len; i > 0; i--) {
    size_t arg_index = i - 1;
    MirBlock *arg_block = payload_block;
    if (arg_index > 0) {
      arg_block = mir_function_add_block(
          builder->fn,
          mir_arena_printf(builder->fn->arena, "match.payload.bb%u.%zu",
                           payload_block->id, arg_index));
      if (!arg_block) {
        return false;
      }
    }

    mir_builder_position_at_end(builder, arg_block);
    Ast *arg_pattern = pattern->data.AST_APPLICATION.args + arg_index;
    Type *payload_type = NULL;
    if (constructor_type->kind == T_CONS &&
        constructor_type->data.T_CONS.args &&
        arg_index < (size_t)constructor_type->data.T_CONS.num_args) {
      payload_type = constructor_type->data.T_CONS.args[arg_index];
    }
    if (!payload_type) {
      payload_type = arg_pattern->type;
    }

    MirValueId field =
        mir_tuple_get(builder, payload_type, arg_pattern, payload, arg_index);
    if (field == MIR_NO_VALUE ||
        !mir_lower_pattern_to_cfg(builder, ctx, arg_pattern, field,
                                  payload_type, next_success, fail_block)) {
      return false;
    }

    next_success = arg_block->id;
  }

  return true;
}

static bool mir_lower_pattern_to_cfg(MirBuilder *builder, MirCtx *ctx,
                                     Ast *pattern, MirValueId value,
                                     Type *value_type, MirBlockId success_block,
                                     MirBlockId fail_block) {
  if (!builder || !ctx || !pattern) {
    return false;
  }

  if (pattern->tag == AST_LET) {
    pattern = pattern->data.AST_LET.binding;
  }

  if (pattern->tag == AST_MATCH_GUARD_CLAUSE) {
    MirBlock *guard_block = mir_function_add_block(builder->fn, "match.guard");
    if (!guard_block) {
      return false;
    }
    if (!mir_lower_pattern_to_cfg(
            builder, ctx, pattern->data.AST_MATCH_GUARD_CLAUSE.test_expr, value,
            value_type, guard_block->id, fail_block)) {
      return false;
    }
    mir_builder_position_at_end(builder, guard_block);
    MirValueId guard =
        mir_expr(builder, pattern->data.AST_MATCH_GUARD_CLAUSE.guard_expr, ctx);
    if (guard == MIR_NO_VALUE) {
      return false;
    }
    mir_builder_set_cond(builder, guard, success_block, fail_block);
    return true;
  }

  if (is_list_type(value_type)) {
    if (pattern->tag == AST_LIST) {
      return mir_lower_list_literal_pattern_to_cfg(builder, ctx, pattern, value,
                                                   value_type, 0, success_block,
                                                   fail_block);
    }
    if (mir_is_list_cons_pattern(pattern)) {
      return mir_lower_list_cons_pattern_to_cfg(
          builder, ctx, pattern, value, value_type,
          pattern->data.AST_APPLICATION.args,
          pattern->data.AST_APPLICATION.args + 1, success_block, fail_block);
    }
  }

  if (pattern->tag == AST_ARRAY && value_type && is_array_type(value_type)) {
    return mir_lower_array_pattern_to_cfg(
        builder, ctx, pattern, value, value_type, success_block, fail_block);
  }

  int constructor_index = -1;
  Type *constructor_type =
      mir_resolve_sum_constructor(value_type, pattern, &constructor_index);
  if (constructor_type) {
    return mir_lower_constructor_pattern_to_cfg(
        builder, ctx, pattern, value, value_type, constructor_type,
        constructor_index, success_block, fail_block);
  }

  switch (pattern->tag) {
  case AST_PLACEHOLDER_ID:
    mir_builder_set_br(builder, success_block);
    return true;
  case AST_IDENTIFIER:
    if (!ast_is_placeholder_id(pattern) &&
        !mir_bind_identifier(ctx, pattern, value)) {
      return false;
    }
    mir_builder_set_br(builder, success_block);
    return true;
  case AST_INT:
  case AST_UINT64:
  case AST_FLOAT:
  case AST_DOUBLE:
  case AST_CHAR:
  case AST_STRING:
  case AST_BOOL: {
    MirValueId literal =
        pattern->tag == AST_STRING
            ? mir_const_string(builder, value_type, pattern,
                                pattern->data.AST_STRING.value,
                                pattern->data.AST_STRING.length)
            : mir_expr(builder, pattern, ctx);
    MirValueId eq =
        mir_eq_for_type(builder, pattern, value_type, value, literal);
    if (eq == MIR_NO_VALUE) {
      return false;
    }
    mir_builder_set_cond(builder, eq, success_block, fail_block);
    return true;
  }
  case AST_VOID: {
    MirValueId literal = mir_expr(builder, pattern, ctx);
    MirValueId eq =
        mir_eq_for_type(builder, pattern, value_type, value, literal);
    if (eq == MIR_NO_VALUE) {
      mir_builder_set_br(builder, success_block);
    } else {
      mir_builder_set_cond(builder, eq, success_block, fail_block);
    }
    return true;
  }
  case AST_TUPLE:
    return mir_lower_tuple_pattern_to_cfg(
        builder, ctx, pattern, value, value_type, 0, success_block, fail_block);
  default:
    return false;
  }
}

static bool mir_bool_literal_pattern(Ast *pattern, bool *out) {
  if (!pattern || pattern->tag != AST_BOOL) {
    return false;
  }
  if (out) {
    *out = pattern->data.AST_BOOL.value;
  }
  return true;
}

static bool mir_match_bool_exhaustive_arms(Ast *ast, size_t *true_index,
                                           size_t *false_index) {
  if (!ast || ast->tag != AST_MATCH || ast->data.AST_MATCH.len != 2 ||
      !ast->data.AST_MATCH.expr || !ast->data.AST_MATCH.expr->type ||
      ast->data.AST_MATCH.expr->type->kind != T_BOOL) {
    return false;
  }

  bool seen_true = false;
  bool seen_false = false;
  for (size_t i = 0; i < ast->data.AST_MATCH.len; i++) {
    Ast *pattern = ast->data.AST_MATCH.branches + (i * 2);
    bool value = false;
    if (!mir_bool_literal_pattern(pattern, &value)) {
      return false;
    }
    if (value) {
      if (seen_true) {
        return false;
      }
      seen_true = true;
      if (true_index) {
        *true_index = i;
      }
    } else {
      if (seen_false) {
        return false;
      }
      seen_false = true;
      if (false_index) {
        *false_index = i;
      }
    }
  }

  return seen_true && seen_false;
}

static bool mir_join_value_to_block(MirBuilder *builder,
                                    MirPhiIncomingVec *incoming,
                                    MirValueId value,
                                    MirBlockId continuation_block,
                                    bool collect_value) {
  if (!builder || !builder->fn || !builder->block ||
      builder->block->term.kind != MIR_TERM_NONE ||
      continuation_block == MIR_NO_BLOCK) {
    return false;
  }

  if (collect_value) {
    if (!incoming || value == MIR_NO_VALUE) {
      return false;
    }
    mir_phi_incoming_vec_push(
        builder->fn->arena, incoming,
        (MirPhiIncoming){.block = builder->block->id, .value = value});
  }

  mir_builder_set_br(builder, continuation_block);
  return true;
}

static MirValueId mir_bool_match_expr(MirBuilder *builder, Ast *ast,
                                      MirCtx *ctx, size_t true_index,
                                      size_t false_index) {
  if (!builder || !builder->fn || !builder->block || !ast || !ctx) {
    return MIR_NO_VALUE;
  }

  MirValueId scrutinee = mir_expr(builder, ast->data.AST_MATCH.expr, ctx);
  if (scrutinee == MIR_NO_VALUE) {
    return MIR_NO_VALUE;
  }

  MirBlock *match_block = builder->block;
  MirBlock *continuation_block =
      mir_function_add_block(builder->fn, "match.cont");
  MirBlock *true_block = mir_function_add_block(builder->fn, "match.true");
  MirBlock *false_block = mir_function_add_block(builder->fn, "match.false");
  if (!continuation_block || !true_block || !false_block) {
    return MIR_NO_VALUE;
  }

  mir_builder_position_at_end(builder, match_block);
  mir_builder_set_cond(builder, scrutinee, true_block->id, false_block->id);

  Ast *true_body = ast->data.AST_MATCH.branches + (true_index * 2) + 1;
  Ast *false_body = ast->data.AST_MATCH.branches + (false_index * 2) + 1;
  bool collect_value = ast->type && ast->type->kind != T_VOID;
  MirPhiIncomingVec incoming = {0};

  MIR_STACK_ALLOC_CTX_PUSH(true_ctx, builder, ctx)
  mir_builder_position_at_end(builder, true_block);
  MirValueId true_value = mir_expr(builder, true_body, &true_ctx);
  if (true_value == MIR_NO_VALUE) {
    mir_builder_set_unreachable_if_open(builder);
  } else {
    mir_join_value_to_block(builder, &incoming, true_value,
                            continuation_block->id, collect_value);
  }

  MIR_STACK_ALLOC_CTX_PUSH(false_ctx, builder, ctx)
  mir_builder_position_at_end(builder, false_block);
  MirValueId false_value = mir_expr(builder, false_body, &false_ctx);
  if (false_value == MIR_NO_VALUE) {
    mir_builder_set_unreachable_if_open(builder);
  } else {
    mir_join_value_to_block(builder, &incoming, false_value,
                            continuation_block->id, collect_value);
  }

  mir_builder_position_at_end(builder, continuation_block);
  if (!collect_value) {
    return mir_const_void(builder, ast->type, ast);
  }
  return mir_phi(builder, ast->type, ast, incoming);
}

static MirValueId mir_match_expr(MirBuilder *builder, Ast *ast, MirCtx *ctx) {
  if (!builder || !builder->fn || !builder->block || !ast ||
      ast->tag != AST_MATCH || !ctx) {
    return MIR_NO_VALUE;
  }

  size_t true_index = 0;
  size_t false_index = 0;
  if (mir_match_bool_exhaustive_arms(ast, &true_index, &false_index)) {
    return mir_bool_match_expr(builder, ast, ctx, true_index, false_index);
  }

  MirArena *arena = builder->fn->arena;
  MirValueId scrutinee = mir_expr(builder, ast->data.AST_MATCH.expr, ctx);
  if (scrutinee == MIR_NO_VALUE) {
    return MIR_NO_VALUE;
  }

  MirBlock *match_block = builder->block;
  MirBlock *no_match_block =
      mir_function_add_block(builder->fn, "match.no_match");
  MirBlock *continuation_block =
      mir_function_add_block(builder->fn, "match.cont");
  if (!no_match_block || !continuation_block) {
    return MIR_NO_VALUE;
  }

  MirBlock *first_test_block =
      ast->data.AST_MATCH.len > 0
          ? mir_function_add_block(builder->fn, "match.arm.0.test")
          : NULL;
  if (ast->data.AST_MATCH.len > 0 && !first_test_block) {
    return MIR_NO_VALUE;
  }
  MirBlockId first_test =
      first_test_block ? first_test_block->id : no_match_block->id;

  mir_builder_position_at_end(builder, match_block);
  mir_builder_set_br(builder, first_test);
  bool collect_value = ast->type && ast->type->kind != T_VOID;
  MirPhiIncomingVec incoming = {0};
  MirBlock *test_block = first_test_block;

  for (size_t i = 0; i < ast->data.AST_MATCH.len; i++) {
    Ast *pattern = ast->data.AST_MATCH.branches + (i * 2);
    Ast *body = ast->data.AST_MATCH.branches + (i * 2) + 1;

    MirBlock *body_block = mir_function_add_block(
        builder->fn, mir_arena_printf(arena, "match.arm.%zu.body", i));
    MirBlock *next_test_block =
        i + 1 < ast->data.AST_MATCH.len
            ? mir_function_add_block(
                  builder->fn,
                  mir_arena_printf(arena, "match.arm.%zu.test", i + 1))
            : NULL;
    MirBlockId fail_block =
        next_test_block ? next_test_block->id : no_match_block->id;
    if (!test_block || !body_block) {
      return MIR_NO_VALUE;
    }

    MIR_STACK_ALLOC_CTX_PUSH(branch_ctx, builder, ctx)
    mir_builder_position_at_end(builder, test_block);
    if (!mir_lower_pattern_to_cfg(builder, &branch_ctx, pattern, scrutinee,
                                  ast->data.AST_MATCH.expr->type,
                                  body_block->id, fail_block)) {
      return MIR_NO_VALUE;
    }

    mir_builder_position_at_end(builder, body_block);
    MirValueId branch_value = mir_expr(builder, body, &branch_ctx);
    if (branch_value == MIR_NO_VALUE) {
      mir_builder_set_unreachable_if_open(builder);
    } else {
      mir_join_value_to_block(builder, &incoming, branch_value,
                              continuation_block->id, collect_value);
    }

    test_block = next_test_block;
  }

  mir_builder_position_at_end(builder, no_match_block);
  if (ast->data.AST_MATCH.allow_no_match && !collect_value) {
    mir_builder_set_br(builder, continuation_block->id);
  } else {
    mir_builder_set_unreachable(builder);
  }

  mir_builder_position_at_end(builder, continuation_block);
  if (!collect_value) {
    return mir_const_void(builder, ast->type, ast);
  }
  return mir_phi(builder, ast->type, ast, incoming);
}

static bool mir_tail_return_value(MirBuilder *builder, Ast *ast, MirCtx *ctx) {
  MirValueId value = mir_expr(builder, ast, ctx);
  if (value == MIR_NO_VALUE) {
    mir_builder_set_unreachable_if_open(builder);
    return false;
  }

  mir_builder_set_return(builder, value);
  return true;
}

static bool mir_tail_body(MirBuilder *builder, Ast *ast, MirCtx *ctx) {
  if (!builder || !ast || ast->tag != AST_BODY) {
    return false;
  }

  AstList *last = NULL;
  for (AstList *item = ast->data.AST_BODY.stmts; item; item = item->next) {
    if (item->ast && item->ast->tag != AST_TYPE_DECL) {
      last = item;
    }
  }

  if (!last) {
    MirValueId value = mir_const_void(builder, &t_void, ast);
    if (value == MIR_NO_VALUE) {
      return false;
    }
    mir_builder_set_return(builder, value);
    return true;
  }

  for (AstList *item = ast->data.AST_BODY.stmts; item && item != last;
       item = item->next) {
    if (item->ast && item->ast->tag == AST_TYPE_DECL) {
      continue;
    }
    if (builder->block && builder->block->term.kind != MIR_TERM_NONE) {
      return true;
    }

    MirValueId value = mir_expr(builder, item->ast, ctx);
    if (value == MIR_NO_VALUE) {
      mir_builder_set_unreachable_if_open(builder);
      return false;
    }
  }

  return mir_tail_expr(builder, last->ast, ctx);
}

static bool mir_tail_let(MirBuilder *builder, Ast *ast, MirCtx *ctx) {
  if (!builder || !ast || ast->tag != AST_LET || !ctx) {
    return false;
  }

  Ast *binding = ast->data.AST_LET.binding;
  Ast *expr = ast->data.AST_LET.expr;
  bool is_module_binding =
      expr && (expr->tag == AST_MODULE ||
               mir_is_specialized_module_binding_expr(builder, expr, ctx));

  if (!ast->data.AST_LET.in_expr) {
    return mir_tail_return_value(builder, ast, ctx);
  }

  MIR_STACK_ALLOC_CTX_PUSH(cont_ctx, builder, ctx)
  cont_ctx.export_bindings = false;
  MirValueId value = mir_let_value(builder, ast, &cont_ctx);
  if (value == MIR_NO_VALUE) {
    mir_builder_set_unreachable_if_open(builder);
    return false;
  }

  if (is_module_binding ||
      mir_current_binding_is_custom_symbol(&cont_ctx, binding)) {
    return mir_tail_expr(builder, ast->data.AST_LET.in_expr, &cont_ctx);
  }

  if (!mir_bind_pattern(builder, &cont_ctx, binding, value,
                        expr ? expr->type : binding->type)) {
    mir_builder_set_unreachable_if_open(builder);
    return false;
  }

  return mir_tail_expr(builder, ast->data.AST_LET.in_expr, &cont_ctx);
}

static bool mir_tail_bool_match_expr(MirBuilder *builder, Ast *ast, MirCtx *ctx,
                                     size_t true_index, size_t false_index) {
  if (!builder || !builder->fn || !builder->block || !ast || !ctx) {
    return false;
  }

  MirValueId scrutinee = mir_expr(builder, ast->data.AST_MATCH.expr, ctx);
  if (scrutinee == MIR_NO_VALUE) {
    return false;
  }

  MirBlock *match_block = builder->block;
  MirBlock *true_block = mir_function_add_block(builder->fn, "match.true");
  MirBlock *false_block = mir_function_add_block(builder->fn, "match.false");
  if (!true_block || !false_block) {
    return false;
  }

  mir_builder_position_at_end(builder, match_block);
  mir_builder_set_cond(builder, scrutinee, true_block->id, false_block->id);

  Ast *true_body = ast->data.AST_MATCH.branches + (true_index * 2) + 1;
  Ast *false_body = ast->data.AST_MATCH.branches + (false_index * 2) + 1;

  MIR_STACK_ALLOC_CTX_PUSH(true_ctx, builder, ctx)
  mir_builder_position_at_end(builder, true_block);
  if (!mir_tail_expr(builder, true_body, &true_ctx)) {
    return false;
  }

  MIR_STACK_ALLOC_CTX_PUSH(false_ctx, builder, ctx)
  mir_builder_position_at_end(builder, false_block);
  return mir_tail_expr(builder, false_body, &false_ctx);
}

static bool mir_tail_match_expr(MirBuilder *builder, Ast *ast, MirCtx *ctx) {
  if (!builder || !builder->fn || !builder->block || !ast ||
      ast->tag != AST_MATCH || !ctx) {
    return false;
  }

  size_t true_index = 0;
  size_t false_index = 0;
  if (mir_match_bool_exhaustive_arms(ast, &true_index, &false_index)) {
    return mir_tail_bool_match_expr(builder, ast, ctx, true_index, false_index);
  }

  MirArena *arena = builder->fn->arena;
  MirValueId scrutinee = mir_expr(builder, ast->data.AST_MATCH.expr, ctx);
  if (scrutinee == MIR_NO_VALUE) {
    return false;
  }

  MirBlock *match_block = builder->block;
  MirBlock *no_match_block =
      mir_function_add_block(builder->fn, "match.no_match");
  if (!no_match_block) {
    return false;
  }

  MirBlock *first_test_block =
      ast->data.AST_MATCH.len > 0
          ? mir_function_add_block(builder->fn, "match.arm.0.test")
          : NULL;
  if (ast->data.AST_MATCH.len > 0 && !first_test_block) {
    return false;
  }

  MirBlockId first_test =
      first_test_block ? first_test_block->id : no_match_block->id;
  mir_builder_position_at_end(builder, match_block);
  mir_builder_set_br(builder, first_test);

  MirBlock *test_block = first_test_block;
  for (size_t i = 0; i < ast->data.AST_MATCH.len; i++) {
    Ast *pattern = ast->data.AST_MATCH.branches + (i * 2);
    Ast *body = ast->data.AST_MATCH.branches + (i * 2) + 1;

    MirBlock *body_block = mir_function_add_block(
        builder->fn, mir_arena_printf(arena, "match.arm.%zu.body", i));
    MirBlock *next_test_block =
        i + 1 < ast->data.AST_MATCH.len
            ? mir_function_add_block(
                  builder->fn,
                  mir_arena_printf(arena, "match.arm.%zu.test", i + 1))
            : NULL;
    MirBlockId fail_block =
        next_test_block ? next_test_block->id : no_match_block->id;
    if (!test_block || !body_block) {
      return false;
    }

    MIR_STACK_ALLOC_CTX_PUSH(branch_ctx, builder, ctx)
    mir_builder_position_at_end(builder, test_block);
    if (!mir_lower_pattern_to_cfg(builder, &branch_ctx, pattern, scrutinee,
                                  ast->data.AST_MATCH.expr->type,
                                  body_block->id, fail_block)) {
      return false;
    }

    mir_builder_position_at_end(builder, body_block);
    if (!mir_tail_expr(builder, body, &branch_ctx)) {
      return false;
    }

    test_block = next_test_block;
  }

  mir_builder_position_at_end(builder, no_match_block);
  if (ast->data.AST_MATCH.allow_no_match && ast->type &&
      ast->type->kind == T_VOID) {
    MirValueId value = mir_const_void(builder, &t_void, ast);
    if (value == MIR_NO_VALUE) {
      return false;
    }
    mir_builder_set_return(builder, value);
  } else {
    mir_builder_set_unreachable(builder);
  }

  return true;
}

static bool mir_tail_expr(MirBuilder *builder, Ast *ast, MirCtx *ctx) {
  if (!builder || !ast) {
    return false;
  }

  switch (ast->tag) {
  case AST_BODY:
    return mir_tail_body(builder, ast, ctx);
  case AST_LET:
    return mir_tail_let(builder, ast, ctx);
  case AST_MATCH:
    return mir_tail_match_expr(builder, ast, ctx);
  case AST_APPLICATION:
    if (mir_tail_self_application(builder, ast, ctx)) {
      return true;
    }
    return mir_tail_return_value(builder, ast, ctx);
  default:
    return mir_tail_return_value(builder, ast, ctx);
  }
}

static const char *mir_application_root_name(Ast *ast) {
  if (!ast || ast->tag != AST_APPLICATION) {
    return NULL;
  }

  Ast *fn = ast->data.AST_APPLICATION.function;
  while (fn && fn->tag == AST_APPLICATION) {
    fn = fn->data.AST_APPLICATION.function;
  }

  if (!fn) {
    return NULL;
  }

  if (fn->tag == AST_IDENTIFIER) {
    return fn->data.AST_IDENTIFIER.value;
  }

  if (fn->tag == AST_RECORD_ACCESS && fn->data.AST_RECORD_ACCESS.member &&
      fn->data.AST_RECORD_ACCESS.member->tag == AST_IDENTIFIER) {
    return fn->data.AST_RECORD_ACCESS.member->data.AST_IDENTIFIER.value;
  }

  return NULL;
}

static bool mir_name_matches_self(const char *name, const char *self_name) {
  if (!name || !self_name) {
    return false;
  }

  if (strcmp(name, self_name) == 0) {
    return true;
  }

  size_t name_len = strlen(name);
  size_t self_len = strlen(self_name);
  if (self_len <= name_len || self_name[self_len - name_len - 1] != '.') {
    return false;
  }

  return strcmp(self_name + self_len - name_len, name) == 0;
}

static bool mir_tail_self_application(MirBuilder *builder, Ast *ast,
                                      MirCtx *ctx) {
  if (!builder || !builder->fn || !ast || ast->tag != AST_APPLICATION) {
    return false;
  }

  const char *name = mir_application_root_name(ast);
  if (!mir_name_matches_self(name, builder->fn->name)) {
    return false;
  }

  MirValueId callee =
      mir_expr(builder, ast->data.AST_APPLICATION.function, ctx);
  if (callee == MIR_NO_VALUE) {
    mir_builder_set_unreachable_if_open(builder);
    return false;
  }

  MirInstr *callee_def = mir_function_find_def_instr(builder->fn, callee);
  if (!callee_def || callee_def->kind != MIR_FN_REF ||
      callee_def->data.fn_ref.fn != builder->fn) {
    return false;
  }

  MirValueIdVec args = {0};
  MirValueId env = mir_self_env(builder->fn, callee_def);
  if (env != MIR_NO_VALUE) {
    mir_value_id_vec_push(builder->fn->arena, &args, env);
  }
  if (!mir_collect_restart_args(builder, ast, ctx, &args)) {
    mir_builder_set_unreachable_if_open(builder);
    return false;
  }

  mir_builder_set_tail_call(builder, callee, args);
  return true;
}

static bool mir_tail_expr_has_self_call(Ast *ast, const char *self_name) {
  if (!ast || !self_name) {
    return false;
  }

  switch (ast->tag) {
  case AST_BODY: {
    AstList *last = NULL;
    for (AstList *item = ast->data.AST_BODY.stmts; item; item = item->next) {
      if (item->ast && item->ast->tag != AST_TYPE_DECL) {
        last = item;
      }
    }
    return last && mir_tail_expr_has_self_call(last->ast, self_name);
  }

  case AST_LET:
    return ast->data.AST_LET.in_expr &&
           mir_tail_expr_has_self_call(ast->data.AST_LET.in_expr, self_name);

  case AST_MATCH: {
    size_t true_index = 0;
    size_t false_index = 0;
    if (mir_match_bool_exhaustive_arms(ast, &true_index, &false_index)) {
      return false;
    }

    for (size_t i = 0; i < ast->data.AST_MATCH.len; i++) {
      Ast *body = ast->data.AST_MATCH.branches + (i * 2) + 1;
      if (mir_tail_expr_has_self_call(body, self_name)) {
        return true;
      }
    }
    return false;
  }

  case AST_APPLICATION: {
    const char *name = mir_application_root_name(ast);
    return mir_name_matches_self(name, self_name);
  }

  default:
    return false;
  }
}

static MirValueId mir_loop_range_expr(MirBuilder *builder, Ast *ast,
                                      MirCtx *ctx) {
  if (!builder || !builder->fn || !builder->block || !ast ||
      ast->tag != AST_LOOP || !ctx) {
    return MIR_NO_VALUE;
  }

  Ast *binding = ast->data.AST_LET.binding;
  Ast *range = ast->data.AST_LET.expr;
  Ast *body = ast->data.AST_LET.in_expr;
  if (!binding || !range || range->tag != AST_RANGE_EXPRESSION || !body) {
    return MIR_NO_VALUE;
  }

  MirValueId start =
      mir_expr(builder, range->data.AST_RANGE_EXPRESSION.from, ctx);
  MirValueId end = mir_expr(builder, range->data.AST_RANGE_EXPRESSION.to, ctx);
  if (start == MIR_NO_VALUE || end == MIR_NO_VALUE) {
    return MIR_NO_VALUE;
  }

  MirBlock *preheader = builder->block;
  MirBlock *cond_block = mir_function_add_block(builder->fn, "loop.cond");
  MirBlock *body_block = mir_function_add_block(builder->fn, "loop.body");
  MirBlock *inc_block = mir_function_add_block(builder->fn, "loop.inc");
  MirBlock *after_block = mir_function_add_block(builder->fn, "loop.after");
  if (!preheader || !cond_block || !body_block || !inc_block || !after_block) {
    return MIR_NO_VALUE;
  }

  mir_builder_set_br(builder, cond_block->id);

  mir_builder_position_at_end(builder, cond_block);
  MirPhiIncomingVec incoming = {0};
  mir_phi_incoming_vec_push(
      builder->fn->arena, &incoming,
      (MirPhiIncoming){.block = preheader->id, .value = start});
  MirValueId index = mir_phi(builder, &t_int, binding, incoming);
  if (index == MIR_NO_VALUE) {
    return MIR_NO_VALUE;
  }

  MirValueId cmp_operands[2] = {index, end};
  MirValueId cond =
      mir_primitive_instr(builder, MIR_OP_ULT, &t_bool, ast, cmp_operands, 2);
  if (cond == MIR_NO_VALUE) {
    return MIR_NO_VALUE;
  }
  mir_builder_set_cond(builder, cond, body_block->id, after_block->id);

  MIR_STACK_ALLOC_CTX_PUSH(loop_ctx, builder, ctx)
  mir_builder_position_at_end(builder, body_block);
  if (!mir_bind_pattern(builder, &loop_ctx, binding, index, &t_int)) {
    mir_builder_set_unreachable_if_open(builder);
    return MIR_NO_VALUE;
  }

  MirValueId body_value = mir_expr(builder, body, &loop_ctx);
  if (body_value == MIR_NO_VALUE) {
    mir_builder_set_unreachable_if_open(builder);
  }
  if (builder->block && builder->block->term.kind == MIR_TERM_NONE) {
    mir_builder_set_br(builder, inc_block->id);
  }

  mir_builder_position_at_end(builder, inc_block);
  MirValueId one = mir_const_int(builder, &t_int, ast, 1);
  MirValueId next_operands[2] = {index, one};
  MirValueId next =
      mir_primitive_instr(builder, MIR_OP_IADD, &t_int, ast, next_operands, 2);
  if (one == MIR_NO_VALUE || next == MIR_NO_VALUE) {
    return MIR_NO_VALUE;
  }

  MirInstr *phi_instr = mir_function_find_def_instr(builder->fn, index);
  if (!phi_instr || phi_instr->kind != MIR_PHI) {
    return MIR_NO_VALUE;
  }
  mir_phi_incoming_vec_push(
      builder->fn->arena, &phi_instr->data.phi.incoming,
      (MirPhiIncoming){.block = inc_block->id, .value = next});
  mir_builder_set_br(builder, cond_block->id);

  mir_builder_position_at_end(builder, after_block);
  return mir_const_void(builder, &t_void, ast);
}

static MirValueId mir_loop_expr(MirBuilder *builder, Ast *ast, MirCtx *ctx) {
  if (!ast || ast->tag != AST_LOOP) {
    return MIR_NO_VALUE;
  }

  Ast *iter = ast->data.AST_LET.expr;
  if (iter && iter->tag == AST_RANGE_EXPRESSION) {
    return mir_loop_range_expr(builder, ast, ctx);
  }

  return MIR_NO_VALUE;
}

MirValueId mir_expr(MirBuilder *builder, Ast *ast, MirCtx *ctx) {
  if (!builder || !ast) {
    return MIR_NO_VALUE;
  }

  switch (ast->tag) {
  case AST_BODY:
    return mir_body(builder, ast, ctx);
  case AST_LET:
    return mir_let(builder, ast, ctx);
  case AST_IDENTIFIER:
    return mir_identifier(builder, ast, ctx);
  case AST_RECORD_ACCESS:
    return mir_record_access(builder, ast, ctx);
  case AST_INT:
    return mir_const_int(builder, ast->type, ast, ast->data.AST_INT.value);
  case AST_UINT64:
    return mir_const_uint64(builder, ast->type, ast,
                            ast->data.AST_UINT64.value);
  case AST_FLOAT:
    return mir_const_float(builder, ast->type, ast, ast->data.AST_FLOAT.value);
  case AST_DOUBLE:
    return mir_const_double(builder, ast->type, ast,
                            ast->data.AST_DOUBLE.value);
  case AST_CHAR:
    return mir_const_char(builder, ast->type, ast, ast->data.AST_CHAR.value);
  case AST_BOOL:
    return mir_const_bool(builder, ast->type, ast, ast->data.AST_BOOL.value);
  case AST_STRING:
    return mir_const_string(builder, ast->type, ast, ast->data.AST_STRING.value,
                            ast->data.AST_STRING.length);
  case AST_FMT_STRING: {
    // Non-print uses need one concatenated String value.
    int count = ast->data.AST_LIST.len;
    if (count == 0) {
      return mir_const_string(builder, ast->type, ast, "", 0);
    }
    MirValueId result = mir_expr(builder, ast->data.AST_LIST.items, ctx);
    if (result == MIR_NO_VALUE) {
      return MIR_NO_VALUE;
    }
    for (int i = 1; i < count; i++) {
      MirValueId part = mir_expr(builder, ast->data.AST_LIST.items + i, ctx);
      result =
          mir_emit_op2(builder, MIR_OP_KIND_STRING_ADD,
                       ast->type ? ast->type : &t_string, ast, result, part);
      if (result == MIR_NO_VALUE) {
        return MIR_NO_VALUE;
      }
    }
    return result;
  }
  case AST_VOID:
    return mir_const_void(builder, ast->type, ast);
  case AST_TYPE_DECL:
    return mir_const_void(builder, ast->type ? ast->type : &t_void, ast);
  case AST_TRAIT_IMPL:
    return mir_trait_impl(builder, ast, ctx);
  case AST_IMPORT:
    return mir_import_value(builder, ast, ctx);
  case AST_TUPLE:
    return mir_tuple_expr(builder, ast, ctx);
  case AST_LIST:
  case AST_EMPTY_CONTAINER:
    return mir_list_expr(builder, ast, ctx);
  case AST_ARRAY:
    return mir_array_expr(builder, ast, ctx);
  case AST_MATCH:
    return mir_match_expr(builder, ast, ctx);
  case AST_LOOP:
    return mir_loop_expr(builder, ast, ctx);
  case AST_APPLICATION:
    return mir_application(builder, ast->type, ast, ctx);
  case AST_LAMBDA:
    return mir_lambda_value(builder, ast, ctx,
                            mir_scoped_lambda_name(builder, ctx, ast), NULL,
                            false);
  case AST_MODULE:
    return mir_const_void(builder, &t_void, ast);
  case AST_EXTERN_FN:
    return mir_extern_fn_value(builder, ast, NULL, ctx);
  case AST_YIELD: {
    return mir_yield_expr(builder, ast, ctx);
  }
  default:
    return MIR_NO_VALUE;
  }
}

static bool mir_populate_function_body(MirProgram *program, MirFunction *fn,
                                       Ast *fn_ast, MirCtx *ctx,
                                       const char *self_name) {
  if (!program || !fn || !fn_ast) {
    return false;
  }

  MirBlock *entry = mir_function_add_block(fn, "entry");
  if (!entry) {
    return false;
  }

  MirBuilder builder;
  mir_builder_init(&builder, program, fn);
  mir_builder_position_at_end(&builder, entry);

  MirCtx fn_ctx = {
      .env = ctx && ctx->env ? ctx->env : program->type_env,
      .frame = NULL,
      .current_module = ctx ? ctx->current_module : program->root_module,
      .export_bindings = false,
      .prefer_global_loads = ylc_config.interactive_mode,
  };
  ht fn_table;
  MirStackFrame fn_frame;
  // In interactive REPL mode, chain the function body's frame to the
  // parent frame so closures can resolve top-level globals (durable
  // MIR_SYMBOL_GLOBAL) via global_load and call durable functions, rather
  // than erroring "unresolved identifier". In one-shot script mode the
  // frame stays isolated (next=NULL): script top-level functions resolve
  // siblings by name (mir_program_find_function_by_name) and don't need
  // the parent chain, and chaining there can mis-resolve symbols.
  MirStackFrame *parent = NULL;
  if (ylc_config.interactive_mode && ctx && ctx->frame) {
    parent = ctx->frame;
  }
  mir_stack_frame_init(program->arena, &fn_table, &fn_frame, parent);
  fn_ctx.frame = &fn_frame;

  if (self_name) {
    MirBuilder self_builder;
    mir_builder_init(&self_builder, program, fn);
    if (!mir_bind_function_symbol(&self_builder, &fn_ctx, self_name, fn, fn_ast,
                                  false)) {
      return false;
    }
  }

  Type *fn_type = fn_ast->type;
  bool is_closure_fn = fn_ast->type && is_closure(fn_ast->type) &&
                       fn_ast->type->closure_meta != NULL;
  if (is_closure_fn) {
    Type *env_type = fn_ast->type->closure_meta;
    MirValueId env_param = mir_function_add_param(fn, "$env", env_type, fn_ast);
    AstList *closed = fn_ast->data.AST_LAMBDA.closed_vals;
    int closed_len = fn_ast->data.AST_LAMBDA.num_closed_vals;
    for (int i = 0; i < closed_len && closed; i++, closed = closed->next) {
      Type *field_type = NULL;
      if (env_type->kind == T_CONS && env_type->data.T_CONS.args &&
          i < env_type->data.T_CONS.num_args) {
        field_type = env_type->data.T_CONS.args[i];
      }
      if (!field_type && closed->ast) {
        field_type = closed->ast->type;
      }

      const char *name = NULL;
      if (closed->ast && closed->ast->tag == AST_IDENTIFIER) {
        name = closed->ast->data.AST_IDENTIFIER.value;
      }

      MirValueId field = mir_extract_field(&builder, field_type, closed->ast,
                                           env_param, (size_t)i, name);
      mir_bind_pattern(&builder, &fn_ctx, closed->ast, field, field_type);
    }
  }

  AstList *param = fn_ast->data.AST_LAMBDA.params;
  for (size_t i = 0; i < fn_ast->data.AST_LAMBDA.len && param;
       i++, param = param->next) {
    Ast *param_ast = param->ast;
    Type *param_type = NULL;
    if (fn_type && fn_type->kind == T_FN) {
      param_type = fn_type->data.T_FN.from;
      fn_type = fn_type->data.T_FN.to;
    }
    if (!param_type && param_ast) {
      param_type = param_ast->type;
    }

    if (is_closure_fn && param_ast && param_ast->tag == AST_VOID) {
      continue;
    }

    const char *param_name = "_";
    if (param_ast && param_ast->tag == AST_IDENTIFIER) {
      param_name = param_ast->data.AST_IDENTIFIER.value;
    }

    MirValueId param_value =
        mir_function_add_param(fn, param_name, param_type, param_ast);
    mir_bind_pattern(&builder, &fn_ctx, param_ast, param_value, param_type);
  }

  Ast *body = fn_ast->data.AST_LAMBDA.body;
  if (is_coroutine_constructor_type(fn_ast->type)) {
    mir_expr(&builder, body, &fn_ctx);
    mir_builder_set_coro_done_if_open(&builder);
    return true;
  }

  if (mir_tail_expr_has_self_call(body, fn->name)) {
    if (!mir_tail_expr(&builder, body, &fn_ctx)) {
      mir_builder_set_unreachable_if_open(&builder);
    }
    return true;
  }

  MirValueId result = mir_expr(&builder, body, &fn_ctx);
  if (result != MIR_NO_VALUE && builder.block &&
      builder.block->term.kind == MIR_TERM_NONE) {
    mir_builder_set_return(&builder, result);
  } else if (result == MIR_NO_VALUE) {
    mir_builder_set_unreachable_if_open(&builder);
  }
  return true;
}

static MirFunction *mir_builder_function(MirProgram *program, Ast *fn_ast,
                                         const char *name, MirCtx *ctx) {
  if (!program || !fn_ast) {
    return NULL;
  }

  MirFunction *fn =
      mir_program_add_function(program, name, fn_ast->type, fn_ast);
  if (!fn) {
    return NULL;
  }
  mir_populate_function_body(program, fn, fn_ast, ctx, NULL);
  return fn;
}

static const char *mir_primitive_op_name(MirPrimitiveOp op) {
  switch (op) {
  case MIR_OP_IEQ:
    return "ieq";
  case MIR_OP_UEQ:
    return "ueq";
  case MIR_OP_FEQ:
    return "feq";
  case MIR_OP_CEQ:
    return "ceq";
  case MIR_OP_BEQ:
    return "beq";
  case MIR_OP_IGT:
    return "igt";
  case MIR_OP_UGT:
    return "ugt";
  case MIR_OP_FGT:
    return "fgt";
  case MIR_OP_CGT:
    return "cgt";
  case MIR_OP_IGTE:
    return "igte";
  case MIR_OP_UGTE:
    return "ugte";
  case MIR_OP_FGTE:
    return "fgte";
  case MIR_OP_CGTE:
    return "cgte";
  case MIR_OP_ILT:
    return "ilt";
  case MIR_OP_ULT:
    return "ult";
  case MIR_OP_FLT:
    return "flt";
  case MIR_OP_CLT:
    return "clt";
  case MIR_OP_ILTE:
    return "ilte";
  case MIR_OP_ULTE:
    return "ulte";
  case MIR_OP_FLTE:
    return "flte";
  case MIR_OP_CLTE:
    return "clte";
  case MIR_OP_LNOT:
    return "lnot";
  case MIR_OP_IADD:
    return "iadd";
  case MIR_OP_UADD:
    return "uadd";
  case MIR_OP_FADD:
    return "fadd";
  case MIR_OP_ISUB:
    return "isub";
  case MIR_OP_USUB:
    return "usub";
  case MIR_OP_FSUB:
    return "fsub";
  case MIR_OP_IMUL:
    return "imul";
  case MIR_OP_UMUL:
    return "umul";
  case MIR_OP_FMUL:
    return "fmul";
  case MIR_OP_IDIV:
    return "idiv";
  case MIR_OP_UDIV:
    return "udiv";
  case MIR_OP_FDIV:
    return "fdiv";
  case MIR_OP_IMOD:
    return "imod";
  case MIR_OP_UMOD:
    return "umod";
  case MIR_OP_FMOD:
    return "fmod";
  }
  return "primitive.unknown";
}

static const char *mir_const_kind_name(MirConstKind kind) {
  switch (kind) {
  case MIR_CONST_KIND_INT:
    return "const.int";
  case MIR_CONST_KIND_UINT64:
    return "const.uint64";
  case MIR_CONST_KIND_FLOAT:
    return "const.float";
  case MIR_CONST_KIND_DOUBLE:
    return "const.double";
  case MIR_CONST_KIND_CHAR:
    return "const.char";
  case MIR_CONST_KIND_BOOL:
    return "const.bool";
  case MIR_CONST_KIND_STRING:
    return "const.string";
  case MIR_CONST_KIND_VOID:
    return "const.void";
  case MIR_CONST_KIND_UNDEF:
    return "const.undef";
  }
  return "const.unknown";
}

/* Textual name of a MIR op kind for the MIR dumper. The RC markers
   (dup/drop/drop-reuse) are the ones inserted by the Perceus pass. */
static const char *mir_op_kind_name(MirOpKind kind) {
  switch (kind) {
  case MIR_OP_KIND_PRIMITIVE:
    return "primitive";
  case MIR_OP_KIND_CAST:
    return "primitive_cast";
  case MIR_OP_KIND_TRUNC_TO_INT:
    return "trunc_to_int";
  case MIR_OP_KIND_TAG_EQ:
    return "tag_eq";
  case MIR_OP_KIND_LIST_IS_EMPTY:
    return "list_is_empty";
  case MIR_OP_KIND_LIST_REVERSE:
    return "list_reverse";
  case MIR_OP_KIND_ARRAY_SIZE:
    return "array_size";
  case MIR_OP_KIND_ARRAY_SET:
    return "array_set";
  case MIR_OP_KIND_PTR_OFFSET:
    return "ptr_offset";
  case MIR_OP_KIND_LOAD:
    return "load";
  case MIR_OP_KIND_LOAD_OWNED:
    return "load_owned";
  case MIR_OP_KIND_STORE:
    return "store";
  case MIR_OP_KIND_GLOBAL_LOAD:
    return "global_load";
  case MIR_OP_KIND_GLOBAL_STORE:
    return "global_store";
  case MIR_OP_KIND_STR:
    return "str";
  case MIR_OP_KIND_PRINT:
    return "print";
  case MIR_OP_KIND_FPRINT:
    return "fprint";
  case MIR_OP_KIND_FLUSH:
    return "flush";
  case MIR_OP_KIND_CSTR:
    return "cstr";
  case MIR_OP_KIND_SIZEOF:
    return "sizeof";
  case MIR_OP_KIND_DLOPEN:
    return "dlopen";
  case MIR_OP_KIND_DYNAMIC:
    return DYNAMIC_BOX;
  case MIR_OP_KIND_DYNAMIC_REBOX:
    return DYNAMIC_REBOX;
  case MIR_OP_KIND_DYNAMIC_SET:
    return DYNAMIC_SET;
  case MIR_OP_KIND_FROM_DYNAMIC:
    return DYNAMIC_READ;
  case MIR_OP_KIND_AS_BYTES:
    return "asbytes";
  case MIR_OP_KIND_TYPEOF:
    return "typeof";
  case MIR_OP_KIND_DUP:
    return "dup";
  case MIR_OP_KIND_DROP:
    return "drop";
  case MIR_OP_KIND_DROP_REUSE:
    return "drop-reuse";
  case MIR_OP_KIND_STRING_ADD:
    return "string_add";
  }
  return "op.unknown";
}

static const char *mir_extract_kind_name(MirExtractKind kind) {
  switch (kind) {
  case MIR_EXTRACT_FIELD:
    return "extract.field";
  case MIR_EXTRACT_VARIANT_TAG:
    return "extract.variant_tag";
  case MIR_EXTRACT_VARIANT_PAYLOAD:
    return "extract.variant_payload";
  case MIR_EXTRACT_LIST_HEAD:
    return "extract.list_head";
  case MIR_EXTRACT_LIST_TAIL:
    return "extract.list_tail";
  case MIR_EXTRACT_ARRAY_AT:
    return "extract.array_at";
  case MIR_EXTRACT_ARRAY_SUCC:
    return "extract.array_succ";
  case MIR_EXTRACT_ARRAY_OFFSET:
    return "extract.array_offset";
  case MIR_EXTRACT_CLOSURE_FN:
    return "extract.closure_fn";
  case MIR_EXTRACT_CLOSURE_ENV:
    return "extract.closure_env";
  }
  return "extract.unknown";
}

/* Textual name of a construct kind for the MIR dumper. */
static const char *mir_construct_kind_name(MirConstructKind kind) {
  switch (kind) {
  case MIR_CONSTRUCT_TUPLE:
    return "construct.tuple";
  case MIR_CONSTRUCT_VARIANT:
    return "construct.variant";
  case MIR_CONSTRUCT_LIST_EMPTY:
    return "construct.list_empty";
  case MIR_CONSTRUCT_LIST_CONS:
    return "construct.list_cons";
  case MIR_CONSTRUCT_ARRAY_LITERAL:
    return "construct.array_literal";
  case MIR_CONSTRUCT_ARRAY_FILL_CONST:
    return "construct.array_fill_const";
  case MIR_CONSTRUCT_ARRAY_FILL_ZEROES:
    return "construct.array_fill_zeroes";
  case MIR_CONSTRUCT_ARRAY_FILL:
    return "construct.array_fill";
  case MIR_CONSTRUCT_ARRAY_RANGE:
    return "construct.array_range";
  case MIR_CONSTRUCT_CLOSURE_ENV:
    return "construct.closure_env";
  case MIR_CONSTRUCT_CLOSURE:
    return "construct.closure";
  }
  return "construct.unknown";
}

static const char *mir_instr_name(MirInstrKind kind) {
  switch (kind) {
  case MIR_CONST:
    return "const";
  case MIR_OP:
    return "op";
  case MIR_PHI:
    return "phi";
  case MIR_EXTRACT:
    return "extract";
  case MIR_CONSTRUCT:
    return "construct";
  case MIR_FN_REF:
    return "fn_ref";
  case MIR_CALL:
    return "call";
  case MIR_CORO_NEW:
    return "coro.new";
  case MIR_CORO_NEXT:
    return "coro.next";
  case MIR_CORO_RESET:
    return "coro.reset";
  }
  return "unknown";
}

static void dump_value(FILE *stream, MirValueId value) {
  if (value == MIR_NO_VALUE) {
    fprintf(stream, "_");
    return;
  }
  fprintf(stream, "%%%u", value);
}

static void dump_escaped_string(FILE *stream, const char *chars, size_t len) {
  if (!chars) {
    len = 0;
  }

  fputc('"', stream);
  for (size_t i = 0; i < len; i++) {
    unsigned char c = (unsigned char)chars[i];
    switch (c) {
    case '\\':
      fputs("\\\\", stream);
      break;
    case '"':
      fputs("\\\"", stream);
      break;
    case '\n':
      fputs("\\n", stream);
      break;
    case '\r':
      fputs("\\r", stream);
      break;
    case '\t':
      fputs("\\t", stream);
      break;
    default:
      if (isprint(c)) {
        fputc(c, stream);
      } else {
        fprintf(stream, "\\x%02x", c);
      }
      break;
    }
  }
  fputc('"', stream);
}

static void dump_char_literal(FILE *stream, char value) {
  fputc('\'', stream);
  switch (value) {
  case '\\':
    fputs("\\\\", stream);
    break;
  case '\'':
    fputs("\\'", stream);
    break;
  case '\n':
    fputs("\\n", stream);
    break;
  case '\r':
    fputs("\\r", stream);
    break;
  case '\t':
    fputs("\\t", stream);
    break;
  default:
    if (isprint((unsigned char)value)) {
      fputc(value, stream);
    } else {
      fprintf(stream, "\\x%02x", (unsigned char)value);
    }
    break;
  }
  fputc('\'', stream);
}

static void dump_value_id_vec(FILE *stream, const MirValueIdVec *values) {
  for (size_t i = 0; i < values->len; i++) {
    if (i > 0) {
      fprintf(stream, ", ");
    }
    dump_value(stream, values->items[i]);
  }
}

static void dump_named_value_id_vec(FILE *stream, const MirValueIdVec *values,
                                    Type *type) {
  const char **names = NULL;
  int name_count = 0;
  if (type && (type->kind == T_CONS || type->kind == T_SUM) &&
      type->data.T_CONS.names) {
    names = type->data.T_CONS.names;
    name_count = type->data.T_CONS.num_args;
  }

  for (size_t i = 0; i < values->len; i++) {
    if (i > 0) {
      fprintf(stream, ", ");
    }
    if (names && i < (size_t)name_count && names[i]) {
      fprintf(stream, "%s: ", names[i]);
    }
    dump_value(stream, values->items[i]);
  }
}

static void dump_call_type(FILE *stream, Type *type) {
  if (!type || type->kind != T_FN) {
    print_type_to_stream(type, stream);
    return;
  }

  fputc('(', stream);
  Type *cur = type;
  while (cur && cur->kind == T_FN) {
    print_type_to_stream(cur->data.T_FN.from, stream);
    fputs(" -> ", stream);
    cur = cur->data.T_FN.to;
  }
  print_type_to_stream(cur, stream);
  fputc(')', stream);
}

static void dump_cast_type(FILE *stream, Type *type) {
  if (type && is_pointer_type(type) && type->data.T_CONS.num_args > 0 &&
      type->data.T_CONS.args && type->data.T_CONS.args[0]) {
    fputs("Ptr of ", stream);
    print_type_to_stream(type->data.T_CONS.args[0], stream);
    return;
  }

  print_type_to_stream(type, stream);
}

static void dump_block_ref(FILE *stream, MirBlockId block) {
  if (block == MIR_NO_BLOCK) {
    fputs("bb?", stream);
    return;
  }
  fprintf(stream, "bb%u", block);
}

static void dump_escape_meta(FILE *stream, const MirFunction *fn,
                             MirValueId value) {
  EscapeMeta *meta = mir_value_escape_meta((MirFunction *)fn, value);
  if (!meta) {
    return;
  }

  fputs(STYLE_DIM " ; ea ", stream);
  switch (meta->status) {
  case EA_STACK_ALLOC:
    fputs("stack", stream);
    break;
  case EA_HEAP_ALLOC:
    fputs("heap", stream);
    break;
  }
  fprintf(stream, "#%u", meta->id);
  if (meta->attributes & EA_ATTR_MUTABLE) {
    fputs(" mutable", stream);
  }
  fputs(STYLE_RESET_ALL, stream);
}

static const char *mir_operand_role_name(MirOperandRole role) {
  switch (role) {
  case MIR_OPERAND_ROLE_VALUE:
    return "value";
  case MIR_OPERAND_ROLE_CALLEE:
    return "callee";
  case MIR_OPERAND_ROLE_SCRUTINEE:
    return "scrutinee";
  case MIR_OPERAND_ROLE_RETURN:
    return "return";
  case MIR_OPERAND_ROLE_CONDITION:
    return "condition";
  case MIR_OPERAND_ROLE_TAG:
    return "tag";
  case MIR_OPERAND_ROLE_CONTAINER:
    return "container";
  case MIR_OPERAND_ROLE_INDEX:
    return "index";
  case MIR_OPERAND_ROLE_ELEMENT:
    return "element";
  case MIR_OPERAND_ROLE_FIELD:
    return "field";
  case MIR_OPERAND_ROLE_FUNCTION:
    return "function";
  case MIR_OPERAND_ROLE_ENV:
    return "env";
  }
  return "unknown";
}

static const char *mir_operand_use_name(MirOperandUse use) {
  switch (use) {
  case MIR_OPERAND_USE_BORROW:
    return "borrow";
  case MIR_OPERAND_USE_CONSUME:
    return "consume";
  }
  return "unknown";
}

static const char *mir_result_ownership_name(MirResultOwnership ownership) {
  switch (ownership) {
  case MIR_RESULT_NONE:
    return "none";
  case MIR_RESULT_OWNED:
    return "owned";
  case MIR_RESULT_BORROWED:
    return "borrowed";
  }
  return "unknown";
}

typedef struct {
  FILE *stream;
  bool any;
} MirDumpOperandMetaCtx;

static bool dump_operand_meta_item(MirInstr *instr, MirOperand operand,
                                   void *ctx) {
  (void)instr;
  MirDumpOperandMetaCtx *dump_ctx = ctx;
  if (!dump_ctx || !dump_ctx->stream) {
    return true;
  }

  if (!dump_ctx->any) {
    fputs(STYLE_DIM " ; ops [", dump_ctx->stream);
    dump_ctx->any = true;
  } else {
    fputs(", ", dump_ctx->stream);
  }

  dump_value(dump_ctx->stream, operand.value);
  fprintf(dump_ctx->stream, ":%s/%s#%zu", mir_operand_role_name(operand.role),
          mir_operand_use_name(operand.use), operand.index);
  return true;
}

static void dump_operand_meta(FILE *stream, const MirInstr *instr) {
  MirDumpOperandMetaCtx ctx = {
      .stream = stream,
      .any = false,
  };
  mir_instr_for_each_operand((MirInstr *)instr, dump_operand_meta_item, &ctx);
  if (ctx.any) {
    fputs("]" STYLE_RESET_ALL, stream);
  }
}

static bool dump_term_operand_meta_item(MirInstr *instr, MirOperand operand,
                                        void *ctx) {
  return dump_operand_meta_item(NULL, operand, ctx);
}

static void dump_term_operand_meta(FILE *stream, const MirTerminator *term) {
  MirDumpOperandMetaCtx ctx = {
      .stream = stream,
      .any = false,
  };
  mir_term_for_each_operand((MirTerminator *)term, dump_term_operand_meta_item,
                            &ctx);
  if (ctx.any) {
    fputs("]" STYLE_RESET_ALL, stream);
  }
}

static void dump_param_summary(FILE *stream, const MirFunction *fn,
                               size_t index) {
  fprintf(stream, " @%s",
          mir_operand_use_name(mir_function_param_use(fn, index)));
}

static void dump_result_summary(FILE *stream, const MirFunction *fn) {
  fprintf(stream, " @%s",
          mir_result_ownership_name(mir_function_result_ownership(fn)));
}

/* Dump one MIR instruction in the textual MIR format. RC markers (dup/drop/
   drop-reuse) are colored to distinguish them from ordinary instructions. */
static void dump_instr(FILE *stream, const MirFunction *fn,
                       const MirInstr *instr) {
  /* dup/drop/drop-reuse are Perceus-inserted markers, shown in magenta. */
  bool rc_instr =
      instr->kind == MIR_OP && (instr->data.op.kind == MIR_OP_KIND_DUP ||
                                instr->data.op.kind == MIR_OP_KIND_DROP ||
                                instr->data.op.kind == MIR_OP_KIND_DROP_REUSE);
  if (rc_instr) {
    fputs(COLOR_MAGENTA, stream);
  }
  fputs("    ", stream);
  dump_value(stream, instr->result);
  const char *name = mir_instr_name(instr->kind);
  if (instr->kind == MIR_OP && instr->data.op.kind == MIR_OP_KIND_PRIMITIVE) {
    name = mir_primitive_op_name(instr->data.op.primitive);
  } else if (instr->kind == MIR_OP) {
    name = mir_op_kind_name(instr->data.op.kind);
  } else if (instr->kind == MIR_EXTRACT) {
    name = mir_extract_kind_name(instr->data.extract.kind);
  } else if (instr->kind == MIR_CONSTRUCT) {
    name = mir_construct_kind_name(instr->data.construct.kind);
  } else if (instr->kind == MIR_CONST) {
    name = mir_const_kind_name(instr->data.const_value.kind);
  }
  fprintf(stream, " = %s", name);

  switch (instr->kind) {
  case MIR_CONST:
    switch (instr->data.const_value.kind) {
    case MIR_CONST_KIND_INT:
      fprintf(stream, " %d", instr->data.const_value.as.int_value);
      break;
    case MIR_CONST_KIND_UINT64:
      fprintf(stream, " %" PRIu64, instr->data.const_value.as.uint64_value);
      break;
    case MIR_CONST_KIND_FLOAT:
      fprintf(stream, " %g", (double)instr->data.const_value.as.float_value);
      break;
    case MIR_CONST_KIND_DOUBLE:
      fprintf(stream, " %g", instr->data.const_value.as.double_value);
      break;
    case MIR_CONST_KIND_CHAR:
      fputc(' ', stream);
      dump_char_literal(stream, instr->data.const_value.as.char_value);
      break;
    case MIR_CONST_KIND_BOOL:
      fprintf(stream, " %s",
              instr->data.const_value.as.bool_value ? "true" : "false");
      break;
    case MIR_CONST_KIND_STRING:
      fputc(' ', stream);
      dump_escaped_string(stream, instr->data.const_value.as.string_value.chars,
                          instr->data.const_value.as.string_value.len);
      break;
    case MIR_CONST_KIND_VOID:
    case MIR_CONST_KIND_UNDEF:
      break;
    }
    break;
  case MIR_PHI:
    fputs(" [", stream);
    for (size_t i = 0; i < instr->data.phi.incoming.len; i++) {
      if (i > 0) {
        fputs(", ", stream);
      }
      MirPhiIncoming incoming = instr->data.phi.incoming.items[i];
      dump_block_ref(stream, incoming.block);
      fputc(':', stream);
      fputc(' ', stream);
      dump_value(stream, incoming.value);
    }
    fputc(']', stream);
    if (instr->type) {
      fputs(STYLE_DIM " : ", stream);
      print_type_to_stream(instr->type, stream);
      fputs(STYLE_RESET_ALL, stream);
    }
    break;
  case MIR_OP:
    switch (instr->data.op.kind) {
    case MIR_OP_KIND_CAST:
      fputc(' ', stream);
      dump_value(stream, instr->data.op.operands[0]);
      fputs(" from ", stream);
      dump_cast_type(stream, instr->data.op.from_type);
      fputs(" to ", stream);
      dump_cast_type(stream, instr->data.op.to_type);
      break;
    case MIR_OP_KIND_TAG_EQ:
      fputc(' ', stream);
      dump_value(stream, instr->data.op.operands[0]);
      fprintf(stream, ", %s#%d",
              instr->data.op.constructor_name ? instr->data.op.constructor_name
                                              : "<constructor>",
              instr->data.op.constructor_index);
      break;
    case MIR_OP_KIND_PRIMITIVE:
      fputc(' ', stream);
      for (size_t i = 0; i < instr->data.op.argc; i++) {
        if (i > 0) {
          fputs(", ", stream);
        }
        dump_value(stream, instr->data.op.operands[i]);
      }
      break;
    case MIR_OP_KIND_GLOBAL_LOAD:
      fprintf(stream, " @%s",
              instr->data.op.global_name ? instr->data.op.global_name
                                         : "<global>");
      if (instr->type) {
        fputs(STYLE_DIM " : ", stream);
        print_type_to_stream(instr->type, stream);
        fputs(STYLE_RESET_ALL, stream);
      }
      break;
    case MIR_OP_KIND_GLOBAL_STORE:
      fprintf(stream, " @%s",
              instr->data.op.global_name ? instr->data.op.global_name
                                         : "<global>");
      for (size_t i = 0; i < instr->data.op.argc; i++) {
        fputs(", ", stream);
        dump_value(stream, instr->data.op.operands[i]);
      }
      if (instr->data.op.to_type) {
        fputs(STYLE_DIM " : ", stream);
        print_type_to_stream(instr->data.op.to_type, stream);
        fputs(STYLE_RESET_ALL, stream);
      }
      break;
    default:
      fputc(' ', stream);
      for (size_t i = 0; i < instr->data.op.argc; i++) {
        if (i > 0) {
          fputs(", ", stream);
        }
        dump_value(stream, instr->data.op.operands[i]);
      }
      if (instr->type) {
        fputs(STYLE_DIM " : ", stream);
        print_type_to_stream(instr->type, stream);
        fputs(STYLE_RESET_ALL, stream);
      }
      break;
    }
    break;
  case MIR_EXTRACT:
    fputc(' ', stream);
    switch (instr->data.extract.kind) {
    case MIR_EXTRACT_FIELD:
      dump_value(stream, instr->data.extract.value);
      fprintf(stream, ", %zu", instr->data.extract.index);
      if (instr->data.extract.name) {
        fprintf(stream, " ; %s", instr->data.extract.name);
      }
      break;
    case MIR_EXTRACT_VARIANT_PAYLOAD:
      dump_value(stream, instr->data.extract.value);
      fprintf(stream, ", %s#%d",
              instr->data.extract.constructor_name
                  ? instr->data.extract.constructor_name
                  : "<constructor>",
              instr->data.extract.constructor_index);
      break;
    case MIR_EXTRACT_ARRAY_AT:
      dump_value(stream, instr->data.extract.value);
      fputs(", ", stream);
      dump_value(stream, instr->data.extract.index_value);
      break;
    case MIR_EXTRACT_ARRAY_OFFSET:
      dump_value(stream, instr->data.extract.index_value);
      fputs(", ", stream);
      dump_value(stream, instr->data.extract.value);
      break;
    case MIR_EXTRACT_VARIANT_TAG:
    case MIR_EXTRACT_LIST_HEAD:
    case MIR_EXTRACT_LIST_TAIL:
    case MIR_EXTRACT_ARRAY_SUCC:
    case MIR_EXTRACT_CLOSURE_FN:
    case MIR_EXTRACT_CLOSURE_ENV:
      dump_value(stream, instr->data.extract.value);
      break;
    }
    if (instr->type) {
      fputs(STYLE_DIM " : ", stream);
      print_type_to_stream(instr->type, stream);
      fputs(STYLE_RESET_ALL, stream);
    }
    break;
  case MIR_CONSTRUCT:
    fputc(' ', stream);
    switch (instr->data.construct.kind) {
    case MIR_CONSTRUCT_TUPLE:
    case MIR_CONSTRUCT_CLOSURE_ENV:
      fputs("{ ", stream);
      dump_named_value_id_vec(stream, &instr->data.construct.items,
                              instr->type);
      fputs(" }", stream);
      break;
    case MIR_CONSTRUCT_VARIANT:
      fprintf(stream, "%s#%d(",
              instr->data.construct.constructor_name
                  ? instr->data.construct.constructor_name
                  : "<constructor>",
              instr->data.construct.constructor_index);
      dump_value_id_vec(stream, &instr->data.construct.items);
      fputc(')', stream);
      break;
    case MIR_CONSTRUCT_LIST_EMPTY:
      break;
    case MIR_CONSTRUCT_LIST_CONS:
      /* A reuse-aware cons prints `@ru %token, %head, %tail` when a
         drop-reuse token is attached (the Perceus pairing rewrote the
         preceding drop into a drop-reuse feeding this cons). Without a token
         it prints `%head, %tail` and the lowering mallocs a fresh node. */
      if (instr->data.construct.reuse_token != MIR_NO_VALUE) {
        fprintf(stream, "@ru ");
        dump_value(stream, instr->data.construct.reuse_token);
        fputs(", ", stream);
      }
      dump_value(stream, instr->data.construct.operands[0]);
      fputs(", ", stream);
      dump_value(stream, instr->data.construct.operands[1]);
      break;
    case MIR_CONSTRUCT_ARRAY_LITERAL:
      fputs("{ ", stream);
      dump_value_id_vec(stream, &instr->data.construct.items);
      fputs(" }", stream);
      break;
    case MIR_CONSTRUCT_ARRAY_FILL_CONST:
    case MIR_CONSTRUCT_ARRAY_FILL:
      dump_value(stream, instr->data.construct.operands[0]);
      fputs(", ", stream);
      dump_value(stream, instr->data.construct.operands[1]);
      break;
    case MIR_CONSTRUCT_ARRAY_FILL_ZEROES:
      dump_value(stream, instr->data.construct.operands[0]);
      break;
    case MIR_CONSTRUCT_ARRAY_RANGE:
      dump_value(stream, instr->data.construct.operands[0]);
      fputs(", ", stream);
      dump_value(stream, instr->data.construct.operands[1]);
      fputs(", ", stream);
      dump_value(stream, instr->data.construct.operands[2]);
      break;
    case MIR_CONSTRUCT_CLOSURE:
      fputs("{ env ", stream);
      dump_value(stream, instr->data.construct.operands[1]);
      fputs(", fn ", stream);
      dump_value(stream, instr->data.construct.operands[0]);
      fputs(" }", stream);
      if (instr->data.construct.impl_name) {
        fprintf(stream, " as $%s", instr->data.construct.impl_name);
      }
      break;
    }
    if (instr->type) {
      fputs(STYLE_DIM " : ", stream);
      print_type_to_stream(instr->type, stream);
      fputs(STYLE_RESET_ALL, stream);
    }
    break;
  case MIR_FN_REF:
    fprintf(stream, " $%s",
            instr->data.fn_ref.name ? instr->data.fn_ref.name : "<anonymous>");
    break;
  case MIR_CALL:
  case MIR_CORO_NEW:
  case MIR_CORO_NEXT:
    fputc(' ', stream);
    if (instr->data.call.builtin) {
      fprintf(stream, "@%s", instr->data.call.builtin->name);
    } else {
      dump_value(stream, instr->data.call.callee);
    }
    if (instr->data.call.specialized_name) {
      const char *prefix =
          instr->data.call.specialized_name[0] == '$' ? " as " : " as $";
      fprintf(stream, "%s%s", prefix, instr->data.call.specialized_name);
    }
    // if (instr->data.call.callee_type) {
    //   fputs(STYLE_DIM " : ", stream);
    //   dump_call_type(stream, instr->data.call.callee_type);
    //   fputs(STYLE_RESET_ALL, stream);
    // }

    fputc('(', stream);
    dump_value_id_vec(stream, &instr->data.call.operands);
    fputc(')', stream);

    if (instr->type) {
      fputs(STYLE_DIM " : ", stream);
      print_type_to_stream(instr->type, stream);
      fputs(STYLE_RESET_ALL, stream);
    }

    break;
  case MIR_CORO_RESET:
    fputc(' ', stream);
    dump_value(stream, instr->data.call.callee);
    if (instr->type) {
      fputs(STYLE_DIM " : ", stream);
      print_type_to_stream(instr->type, stream);
      fputs(STYLE_RESET_ALL, stream);
    }
    break;
  }

  dump_escape_meta(stream, fn, instr->result);
  dump_operand_meta(stream, instr);
  if (rc_instr) {
    fputs(STYLE_RESET_ALL, stream);
  }
  fputc('\n', stream);
}

static void dump_term(FILE *stream, const MirTerminator *term) {
  switch (term->kind) {
  case MIR_TERM_NONE:
    fprintf(stream, "    <no terminator>\n");
    break;
  case MIR_TERM_RETURN:
    fprintf(stream, "    return ");
    dump_value(stream, term->value);
    dump_term_operand_meta(stream, term);
    fputc('\n', stream);
    break;
  case MIR_TERM_BR:
    fputs("    br ", stream);
    dump_block_ref(stream, term->target);
    fputc('\n', stream);
    break;
  case MIR_TERM_COND:
    fputs("    cond ", stream);
    dump_value(stream, term->cond);
    fputs(", ", stream);
    dump_block_ref(stream, term->then_block);
    fputs(", ", stream);
    dump_block_ref(stream, term->else_block);
    dump_term_operand_meta(stream, term);
    fputc('\n', stream);
    break;
  case MIR_TERM_YIELD:
    fputs("    yield ", stream);
    dump_value(stream, term->value);
    fputs(", ", stream);
    dump_block_ref(stream, term->target);
    dump_term_operand_meta(stream, term);
    fputc('\n', stream);
    break;
  case MIR_TERM_CORO_RESTART:
    fputs("    coro.restart ", stream);
    dump_block_ref(stream, term->target);
    if (term->args.len > 0) {
      fputs("(", stream);
      dump_value_id_vec(stream, &term->args);
      fputs(")", stream);
    }
    dump_term_operand_meta(stream, term);
    fputc('\n', stream);
    break;
  case MIR_TERM_CORO_DONE:
    fputs("    coro.done\n", stream);
    break;
  case MIR_TERM_TAIL_CALL:
    fputs("    tail_call ", stream);
    dump_value(stream, term->value);
    fputc('(', stream);
    dump_value_id_vec(stream, &term->args);
    fputc(')', stream);
    dump_term_operand_meta(stream, term);
    fputc('\n', stream);
    break;
  case MIR_TERM_UNREACHABLE:
    fputs("    unreachable\n", stream);
    break;
  }
}

static Type *mir_dump_function_return_type(const MirFunction *fn) {
  if (!fn || !fn->type) {
    return NULL;
  }

  Type *type = fn->type;
  bool has_env_param = false;
  for (size_t i = 0; i < fn->params.len; i++) {
    MirParam *param = &fn->params.items[i];
    if (param->name && strcmp(param->name, "$env") == 0) {
      has_env_param = true;
      if (!(type && type->kind == T_FN && type->data.T_FN.from && param->type &&
            types_equal(type->data.T_FN.from, param->type))) {
        continue;
      }
    }
    if (type && type->kind == T_FN) {
      type = type->data.T_FN.to;
    }
  }

  if (has_env_param && type && type->kind == T_FN && type->data.T_FN.from &&
      type->data.T_FN.from->kind == T_VOID) {
    return type->data.T_FN.to;
  }
  // A nullary function (T_FN from T_VOID to X) has no real parameter, so its
  // return type is X regardless of how many params the MIR function carries.
  // A closure value is also a T_FN, but it is a value type, not a function
  // type, so it must not be unwrapped here.
  if (type && type->kind == T_FN && !is_closure(type) && type->data.T_FN.from &&
      type->data.T_FN.from->kind == T_VOID) {
    return type->data.T_FN.to;
  }
  return type;
}

static const char *mir_coro_op_name(MirCoroOp op) {
  switch (op) {
  case MIR_CORO_OP_NONE:
    return NULL;
  case MIR_CORO_OP_ITER_LIST:
    return "iter.list";
  case MIR_CORO_OP_ITER_ARRAY:
    return "iter.array";
  case MIR_CORO_OP_ITER_ARRAY_LOOP:
    return "iter.array_loop";
  case MIR_CORO_OP_MAP:
    return "map";
  case MIR_CORO_OP_MAP_OPT:
    return "map_opt";
  case MIR_CORO_OP_LOOP:
    return "loop";
  case MIR_CORO_OP_REPEAT:
    return "repeat";
  case MIR_CORO_OP_ZIP:
    return "zip";
  }
  return NULL;
}

void dump_function(FILE *stream, const MirFunction *fn) {
  if (!stream || !fn) {
    return;
  }

  fprintf(stream, "%sfn %s(", fn->is_extern ? "extern " : "",
          fn->name ? fn->name : "<anonymous>");
  for (size_t i = 0; i < fn->params.len; i++) {
    MirParam *param = &fn->params.items[i];
    if (i > 0) {
      fputs(", ", stream);
    }
    dump_value(stream, param->value);
    if (param->name) {
      fprintf(stream, " %s", param->name);
    }
    if (param->type) {
      fputs(STYLE_DIM ": ", stream);
      if (param->name && strcmp(param->name, "$env") == 0) {
        fputc('&', stream);
      }
      print_type_to_stream(param->type, stream);
      dump_param_summary(stream, fn, i);
      fputs(STYLE_RESET_ALL, stream);
    } else {
      fputs(STYLE_DIM, stream);
      dump_param_summary(stream, fn, i);
      fputs(STYLE_RESET_ALL, stream);
    }
  }
  fputc(')', stream);
  Type *return_type = mir_dump_function_return_type(fn);
  if (return_type) {
    fputs(STYLE_DIM " -> ", stream);
    print_type_to_stream(return_type, stream);
    dump_result_summary(stream, fn);
    fputs(STYLE_RESET_ALL, stream);
  }
  const char *coro_op = mir_coro_op_name(fn->metadata.coro_op);
  if (coro_op) {
    fprintf(stream, " @coro(%s)", coro_op);
  }
  if (fn->metadata.skip_rc_markers) {
    fputs(STYLE_DIM " @skip_rc" STYLE_RESET_ALL, stream);
  }
  if (fn->is_extern) {
    fputs(";\n", stream);
    return;
  }
  fputs(" {\n", stream);
  for (size_t i = 0; i < fn->blocks.len; i++) {
    const MirBlock *block = fn->blocks.items[i];
    fprintf(stream, "  bb%u", block->id);
    if (block->name) {
      fprintf(stream, " %s", block->name);
    }
    fputs(":\n", stream);
    for (size_t j = 0; j < block->instrs.len; j++) {
      dump_instr(stream, fn, &block->instrs.items[j]);
    }
    dump_term(stream, &block->term);
  }
  fputs("}\n", stream);
}

static bool mir_build_test_top(MirProgram *program, Ast *prog, MirCtx *root_ctx,
                               MirBuilder *builder) {
  Ast *test_module = mir_get_test_module_ast(prog);
  if (!test_module) {
    // No test module: $top is a Bool entry point, so terminate it with
    // `return true` rather than leaving it open for the LLVM lowering.
    if (builder->block && builder->block->term.kind == MIR_TERM_NONE) {
      mir_builder_set_return(builder,
                             mir_const_bool(builder, &t_bool, prog, true));
    }
    return true;
  }
  AstList *stmts =
      mir_test_module_stmts(program ? program->arena : NULL, test_module);

  if (!program || !root_ctx || !builder || !builder->fn || !test_module ||
      !stmts) {
    return false;
  }

  const char *module_name =
      mir_qualified_symbol_name(program, root_ctx, "test");
  MirModule *module =
      mir_program_add_module(program, module_name, test_module->type,
                             test_module, root_ctx->current_module);
  if (!module) {
    return false;
  }

  MirSymbol *symbol =
      mir_symbol_new(mir_scope_arena(root_ctx), MIR_SYMBOL_MODULE,
                     test_module->type, test_module, root_ctx->current_module);
  if (!symbol) {
    return false;
  }
  symbol->as.module = module->id;
  if (!mir_bind_export_symbol(builder, root_ctx, "test", symbol)) {
    return false;
  }

  ht module_table;
  MirStackFrame module_frame;
  mir_stack_frame_init(program->arena, &module_table, &module_frame, NULL);
  MirCtx module_ctx = {
      .env = root_ctx->env,
      .frame = &module_frame,
      .current_module = module->id,
      .export_bindings = true,
  };

  MirFunction *init_fn =
      mir_build_module_init_fn(builder, module, test_module, &module_ctx);
  if (!init_fn || !mir_emit_call_to_fn(builder, init_fn, test_module)) {
    mir_builder_set_unreachable_if_open(builder);
    return false;
  }

  MirModuleId test_module_id = module->id;

  MirValueId result = mir_const_bool(builder, &t_bool, test_module, true);
  if (result == MIR_NO_VALUE) {
    mir_builder_set_unreachable_if_open(builder);
    return false;
  }

  Type *report_result_type = type_fn(&t_ptr, type_fn(&t_bool, &t_void));
  Type *report_totals_type = type_fn(&t_int, type_fn(&t_int, &t_void));
  MirFunction *report_result_fn = mir_program_add_extern_function(
      program, "_report_test_result", report_result_type, test_module);
  MirFunction *report_totals_fn = mir_program_add_extern_function(
      program, "_report_test_totals", report_totals_type, test_module);
  if (!report_result_fn || !report_totals_fn) {
    mir_builder_set_unreachable_if_open(builder);
    return false;
  }
  MirValueId report_result_ref =
      mir_fn_ref(builder, report_result_type, test_module, report_result_fn);
  MirValueId report_totals_ref =
      mir_fn_ref(builder, report_totals_type, test_module, report_totals_fn);
  MirValueId num_tests = mir_const_int(builder, &t_int, test_module, 0);
  MirValueId num_passes = mir_const_int(builder, &t_int, test_module, 0);
  if (report_result_ref == MIR_NO_VALUE || report_totals_ref == MIR_NO_VALUE ||
      num_tests == MIR_NO_VALUE || num_passes == MIR_NO_VALUE) {
    mir_builder_set_unreachable_if_open(builder);
    return false;
  }

  for (AstList *item = stmts; item; item = item->next) {
    Ast *stmt = item->ast;
    if (!mir_is_test_binding(stmt)) {
      if (stmt && stmt->tag == AST_TYPE_DECL) {
        continue;
      }
      continue;
    }

    const char *test_name =
        stmt->data.AST_LET.binding->data.AST_IDENTIFIER.value;
    MirSymbol *member_symbol =
        mir_module_lookup_symbol(program, test_module_id, test_name, false);
    if (!member_symbol) {
      mir_builder_set_unreachable_if_open(builder);
      return false;
    }

    Type *sym_type = member_symbol->type ? member_symbol->type : &t_bool;
    MirValueId value = MIR_NO_VALUE;
    if (sym_type->kind == T_FN) {
      MirValueId callee =
          mir_symbol_to_value(builder, stmt, NULL, member_symbol, sym_type);
      if (callee == MIR_NO_VALUE) {
        mir_builder_set_unreachable_if_open(builder);
        return false;
      }
      MirInstr call = mir_make_instr(MIR_CALL, &t_bool, stmt);
      mir_emit_call_init(&call, callee, NULL, sym_type);
      mir_call_apply_callee_summary(builder, &call);
      value = mir_builder_append_instr(builder, call);
    } else {
      value = mir_symbol_to_value(builder, stmt, NULL, member_symbol, sym_type);
    }

    if (value == MIR_NO_VALUE) {
      mir_builder_set_unreachable_if_open(builder);
      return false;
    }

    MirValueId one = mir_const_int(builder, &t_int, stmt, 1);
    MirValueId pass_increment =
        mir_primitive_cast(builder, &t_bool, &t_int, stmt, value);
    if (one == MIR_NO_VALUE || pass_increment == MIR_NO_VALUE) {
      mir_builder_set_unreachable_if_open(builder);
      return false;
    }
    num_tests = mir_iadd(builder, &t_int, stmt, num_tests, one);
    num_passes = mir_iadd(builder, &t_int, stmt, num_passes, pass_increment);
    if (num_tests == MIR_NO_VALUE || num_passes == MIR_NO_VALUE) {
      mir_builder_set_unreachable_if_open(builder);
      return false;
    }

    MirValueId name =
        mir_const_string(builder, &t_ptr, stmt, test_name, strlen(test_name));
    if (name == MIR_NO_VALUE) {
      mir_builder_set_unreachable_if_open(builder);
      return false;
    }

    MirInstr report_call = mir_make_instr(MIR_CALL, &t_void, stmt);
    mir_emit_call_init(&report_call, report_result_ref, NULL,
                       report_result_type);
    mir_call_push_operand(program->arena, &report_call, name,
                          MIR_OPERAND_USE_BORROW);
    mir_call_push_operand(program->arena, &report_call, value,
                          MIR_OPERAND_USE_BORROW);
    mir_call_apply_callee_summary(builder, &report_call);
    if (mir_builder_append_instr(builder, report_call) == MIR_NO_VALUE) {
      mir_builder_set_unreachable_if_open(builder);
      return false;
    }

    result = mir_bool_and_values(builder, stmt, result, value);
    if (result == MIR_NO_VALUE) {
      mir_builder_set_unreachable_if_open(builder);
      return false;
    }
  }

  MirInstr totals_call = mir_make_instr(MIR_CALL, &t_void, test_module);
  mir_emit_call_init(&totals_call, report_totals_ref, NULL, report_totals_type);
  mir_call_push_operand(program->arena, &totals_call, num_passes,
                        MIR_OPERAND_USE_BORROW);
  mir_call_push_operand(program->arena, &totals_call, num_tests,
                        MIR_OPERAND_USE_BORROW);
  mir_call_apply_callee_summary(builder, &totals_call);
  if (mir_builder_append_instr(builder, totals_call) == MIR_NO_VALUE) {
    mir_builder_set_unreachable_if_open(builder);
    return false;
  }

  if (builder->block && builder->block->term.kind == MIR_TERM_NONE) {
    mir_builder_set_return(builder, result);
  }
  return true;
}

// Register durable top-level functions (bound into the persistent root
// frame in a prior REPL input) into the current program's functions
// vector, assigning a fresh per-program id for declaration order. The
// durable MirFunction * is the identity; references resolve by pointer,
// so this is purely so lower_mir declares/lowers them in this program.
// Safe to call on the root frame only (where durable symbols live);
// nested frames have no durable entries. `ht_set` must not be called
// during iteration, and this only reads, so it is fine.
static void mir_register_function_once(MirProgram *program, MirFunction *fn) {
  if (!program || !program->arena || !fn) {
    return;
  }

  for (size_t i = 0; i < program->functions.len; i++) {
    if (program->functions.items[i] == fn) {
      return;
    }
  }

  fn->id = (MirFunctionId)program->functions.len;
  MIR_VEC_PUSH(program->arena, &program->functions, MirFunction *, fn);
}

// Retained extension helpers can first become reachable in a later REPL input.
static void mir_register_fn_refs(MirProgram *program) {
  for (size_t i = program->imported_functions; i < program->functions.len; i++) {
    MirFunction *owner = program->functions.items[i];
    if (!owner) {
      continue;
    }

    for (size_t bi = 0; bi < owner->blocks.len; bi++) {
      MirBlock *block = owner->blocks.items ? owner->blocks.items[bi] : NULL;
      if (!block) {
        continue;
      }

      for (size_t ii = 0; ii < block->instrs.len; ii++) {
        MirInstr *instr = &block->instrs.items[ii];
        if (instr->kind == MIR_FN_REF && instr->data.fn_ref.fn &&
            instr->data.fn_ref.fn->arena == program->durable_arena) {
          mir_register_function_once(program, instr->data.fn_ref.fn);
        }

        if (mir_instr_is_call_like(instr) && instr->data.call.specialized_fn &&
            instr->data.call.specialized_fn->arena == program->durable_arena) {
          mir_register_function_once(program, instr->data.call.specialized_fn);
        }
      }
    }
  }
}

static void mir_register_durable_functions(MirProgram *program,
                                           MirStackFrame *frame) {
  if (!program || !program->arena || !frame || !frame->table) {
    return;
  }

  hti it = ht_iterator(frame->table);
  while (ht_next(&it)) {
    MirSymbol *symbol = it.value;
    if (!symbol || symbol->module_member_name ||
        (symbol->kind != MIR_SYMBOL_FUNCTION &&
         symbol->kind != MIR_SYMBOL_EXTERN_FUNCTION) ||
        !symbol->as.function) {
      continue;
    }
    mir_register_function_once(program, symbol->as.function);
  }

  mir_register_fn_refs(program);
}

MirProgram *mir_build_program(MirArena *arena, Ast *prog_ast, MirCtx *ctx) {

  if (!arena) {
    return NULL;
  }

  // Bump the generation before any symbols are created in this program
  // so every symbol bound during this build stamps the same generation.
  // Persistent top-level symbols from a prior MirProgram keep their old
  // generation and are skipped by id-keyed lookups in the new program
  // (see mir_ctx_lookup_value).
  unsigned program_generation = ++mir_current_generation;

  MirCtx fallback_ctx = {.env = NULL, .current_module = MIR_NO_MODULE};
  if (!ctx) {
    ctx = &fallback_ctx;
  }

  MirCtx build_ctx = *ctx;
  ht root_table;
  MirStackFrame root_frame;
  if (!build_ctx.frame) {
    mir_stack_frame_init(arena, &root_table, &root_frame, NULL);
    build_ctx.frame = &root_frame;
  }

  MirProgram *program =
      mir_arena_alloc(arena, sizeof(MirProgram), MIR_ALIGNOF(MirProgram));

  if (!program) {
    return NULL;
  }

  memset(program, 0, sizeof(MirProgram));
  program->arena = arena;
  program->type_env = build_ctx.env;
  program->generation = program_generation;
  // Keep imported IDs stable. Appends must allocate caller-owned vectors.
  if (build_ctx.imports) {
    program->functions = build_ctx.imports->functions;
    program->modules = build_ctx.imports->modules;
    program->functions.cap = program->functions.len;
    program->modules.cap = program->modules.len;
    program->imported_functions = program->functions.len;
  }
  // Inherit the durable builtin cache + durable arena from the persistent
  // root frame so core builtins are allocated once and reused across
  // MirPrograms (durable function bodies hold MirBuiltinSymbol * pointers
  // that must stay valid after the defining program is freed).
  for (MirStackFrame *frame = build_ctx.frame; frame; frame = frame->next) {
    if (!frame->next) {
      program->durable_builtins = frame->durable_builtins;
      program->durable_arena = frame->durable_arena;
      break;
    }
  }
  ht_init_with_allocator(
      &program->builtins,
      (ht_allocator){.alloc = mir_ht_alloc, .free = NULL, .ctx = arena});
  mir_register_core_builtins(program);
  MirProgram *saved_program = ylc_mir_program;
  MirCtx *saved_ctx = ylc_mir_ctx;
  ylc_mir_program = program;
  ylc_mir_ctx = &build_ctx;
  ylc_run_mir_program_init_hooks(program, &build_ctx);
  ylc_mir_program = saved_program;
  ylc_mir_ctx = saved_ctx;
  MirModule *root_module = mir_program_add_module(
      program, NULL, prog_ast ? prog_ast->type : NULL, prog_ast, MIR_NO_MODULE);
  program->root_module = root_module ? root_module->id : MIR_NO_MODULE;
  program->build_module = program->root_module;
  build_ctx.current_module = program->root_module;
  build_ctx.export_bindings = true;

  // Register durable top-level functions from the persistent root frame
  // into this program so they get declared/lowered here. Durable functions
  // (bound in a prior REPL input) live on the root frame; nested frames
  // have none.
  for (MirStackFrame *frame = build_ctx.frame; frame; frame = frame->next) {
    if (!frame->next) {
      mir_register_durable_functions(program, frame);
      break;
    }
  }

  MirFunction *top = mir_program_add_function(
      program, "$top", ylc_config.test_mode ? &t_bool : &t_void, prog_ast);
  MirBlock *entry = mir_function_add_block(top, "entry");

  if (!top || !entry) {
    return program;
  }

  MirBuilder builder;
  mir_builder_init(&builder, program, top);
  mir_builder_position_at_end(&builder, entry);

  MirValueId result = mir_expr(&builder, prog_ast, &build_ctx);
  Type *result_type =
      result != MIR_NO_VALUE ? mir_function_value_type(top, result) : NULL;
  if (result_type && !ylc_config.test_mode) {
    top->type = result_type;
    top->summary.result = mir_default_result_ownership(result_type);
  }

  if (ylc_config.interactive_mode) {
    // Echo the top-level expression: print the type name, then print the
    // value when it's printable (not void/fn/module). Both prints borrow
    // the result (STR/PRINT operands default to MIR_OPERAND_USE_BORROW),
    // and the printed values are stack-allocated scratch — nothing after
    // the print consumes them.
    if (result != MIR_NO_VALUE && result_type) {
      bool printable = result_type->kind != T_VOID &&
                       result_type->kind != T_FN && !is_module(result_type);
      char *type_name = type_to_string_dynamic(result_type);
      if (type_name) {
        // Append ": " so the echoed line reads "<Type>: <value>"; for
        // non-printable results (void/fn/module) print the type alone.
        char *label = printable
                          ? mir_arena_printf(program->arena, "%s: ", type_name)
                          : mir_arena_strdup(program->arena, type_name);
        free(type_name);
        if (label) {
          MirValueId type_str = mir_const_string(&builder, &t_string, prog_ast,
                                                 label, strlen(label));
          if (type_str != MIR_NO_VALUE) {
            mir_emit_op1(&builder, MIR_OP_KIND_PRINT, &t_void, prog_ast,
                         type_str);
          }
        }
      }
      if (printable) {
        MirValueId value_str = mir_emit_op1(&builder, MIR_OP_KIND_STR,
                                            &t_string, prog_ast, result);
        if (value_str != MIR_NO_VALUE) {
          mir_emit_op1(&builder, MIR_OP_KIND_PRINT, &t_void, prog_ast,
                       value_str);
        }
      }
      mir_emit_op0(&builder, MIR_OP_KIND_FLUSH, &t_void, prog_ast);
    }
  }

  if (ylc_config.test_mode) {
    mir_build_test_top(program, prog_ast, &build_ctx, &builder);
  } else if (result != MIR_NO_VALUE && builder.block &&
             builder.block->term.kind == MIR_TERM_NONE) {
    mir_builder_set_return(&builder, result);
  } else if (result == MIR_NO_VALUE && builder.block &&
             (builder.block->term.kind == MIR_TERM_NONE ||
              builder.block->term.kind == MIR_TERM_UNREACHABLE)) {
    mir_builder_set_return(&builder, MIR_NO_VALUE);
  }

  mir_register_fn_refs(program);

  return program;
}

bool mir_program_had_error(MirProgram *program) {
  return !program || program->had_error;
}

void mir_program_destroy(MirProgram *program) { (void)program; }

/* Returns true if `value` is one of `fn`'s managed entry parameters. Borrowed
   parameters (MIR_OPERAND_USE_BORROW) are owned by the caller and must never be
   dropped or moved by the callee; only consumed parameters carry ownership. */
static bool mir_param_is_consume(const MirFunction *fn, MirValueId value) {
  if (!fn || value == MIR_NO_VALUE) {
    return false;
  }
  for (size_t i = 0; i < fn->params.len; i++) {
    if (fn->params.items[i].value == value) {
      return mir_function_param_use(fn, i) == MIR_OPERAND_USE_CONSUME;
    }
  }
  return false;
}

/* Visitor state for scanning a function body to decide whether an entry
   parameter is ever used in a consuming position. If it never is, the
   parameter only borrows its argument and the caller need not dup it. */
typedef struct {
  const MirFunction *fn;
  MirValueId param_value;
  bool any_consume;
  bool any_use;
  bool any_phi;
} MirParamConsumeScan;

static bool mir_scan_param_consume_operand(MirInstr *instr, MirOperand operand,
                                           void *ctx) {
  MirParamConsumeScan *scan = ctx;
  if (!scan || operand.value != scan->param_value) {
    return true;
  }
  scan->any_use = true;
  /* A parameter that flows into a phi may be selected and returned/moved by a
     branch that doesn't otherwise consume it; the phi's operand is marked
     borrow, but selecting it for an owning return is a move. Be conservative
     and keep such parameters owned. */
  if (instr && instr->kind == MIR_PHI) {
    scan->any_phi = true;
  }
  if (operand.use == MIR_OPERAND_USE_CONSUME && instr &&
      instr->kind == MIR_CALL && instr->data.call.callee != MIR_NO_VALUE) {
    MirInstr *callee_def = mir_function_find_def_instr((MirFunction *)scan->fn,
                                                       instr->data.call.callee);
    if (callee_def && callee_def->kind == MIR_FN_REF &&
        callee_def->data.fn_ref.fn == scan->fn &&
        operand.index < scan->fn->params.len &&
        scan->fn->params.items[operand.index].value == scan->param_value) {
      // Only forwarding to the same parameter preserves its ownership role.
      return true;
    }
  }
  if (operand.use == MIR_OPERAND_USE_CONSUME) {
    scan->any_consume = true;
    return false;
  }
  return true;
}

/* Infer, for one function, the ownership mode of each entry parameter from its
   body. A parameter can be BORROW if it is never used in a consuming position
   (move into a consuming call operand, store into an owning slot, returned by
   ownership, or moved into an owning aggregate). Extern/builtin functions have
   no in-module body to scan and keep their explicit modes. Returns true if any
   parameter mode changed. */
static bool mir_function_returns_capturing(const MirFunction *fn) {
  if (!fn || !fn->type || fn->type->kind != T_FN) {
    return false;
  }
  /* A coroutine constructor builds a value that resumes across suspension
     points and retains borrowed parameters for the coroutine's lifetime, so
     its parameters must stay owned. A closure-returning function likewise
     hands the caller a value that outlives the call and captures an
     environment. */
  if (is_coroutine_constructor_type(fn->type)) {
    return true;
  }
  Type *result = fn->type->data.T_FN.to;
  if (result && (is_coroutine_type(result) || is_closure(result))) {
    return true;
  }
  return false;
}

static bool mir_infer_function_param_uses(MirFunction *fn) {
  if (!fn || fn->is_extern || fn->blocks.len == 0) {
    return false;
  }

  /* Coroutines and closure-returning functions retain borrowed values beyond
     the call, so their parameters keep their construction-time ownership modes.
   */
  if (mir_function_returns_capturing(fn)) {
    return false;
  }

  bool changed = false;
  for (size_t pi = 0; pi < fn->params.len; pi++) {
    MirValueId param_value = fn->params.items[pi].value;
    if (param_value == MIR_NO_VALUE) {
      continue;
    }
    /* Skip parameters already marked borrow by construction (closure env,
       void params); they must stay borrowed. */
    if (mir_function_param_use(fn, pi) == MIR_OPERAND_USE_BORROW) {
      continue;
    }

    MirParamConsumeScan scan = {.fn = fn,
                                .param_value = param_value,
                                .any_consume = false,
                                .any_use = false,
                                .any_phi = false};
    for (size_t bi = 0; bi < fn->blocks.len && !scan.any_consume; bi++) {
      MirBlock *block = fn->blocks.items ? fn->blocks.items[bi] : NULL;
      if (!block) {
        continue;
      }
      for (size_t ii = 0; ii < block->instrs.len && !scan.any_consume; ii++) {
        mir_instr_for_each_operand(&block->instrs.items[ii],
                                   mir_scan_param_consume_operand, &scan);
      }
      if (!scan.any_consume) {
        mir_term_for_each_operand(&block->term, mir_scan_param_consume_operand,
                                  &scan);
      }
    }

    /* Only promote a parameter to BORROW when it is actually used (a sink that
       ignores its argument keeps CONSUME so the caller transfers ownership and
       the callee drops it, matching the documented consuming-call behavior),
       none of those uses take ownership of it, and it does not flow into a phi
       (which may select it for an owning return/move). */
    if (scan.any_use && !scan.any_consume && !scan.any_phi &&
        mir_function_param_use(fn, pi) != MIR_OPERAND_USE_BORROW) {
      mir_function_set_param_use(fn, pi, MIR_OPERAND_USE_BORROW);
      changed = true;
    }
  }
  return changed;
}

/* A callee's inferred parameter modes change how every call to it should treat
   its operands. Re-apply the (possibly updated) callee summary to all calls in
   the program. */
static void mir_reapply_call_summaries(MirProgram *program) {
  if (!program) {
    return;
  }
  for (size_t fi = program->imported_functions; fi < program->functions.len; fi++) {
    MirFunction *fn =
        program->functions.items ? program->functions.items[fi] : NULL;
    if (!fn) {
      continue;
    }
    for (size_t bi = 0; bi < fn->blocks.len; bi++) {
      MirBlock *block = fn->blocks.items ? fn->blocks.items[bi] : NULL;
      if (!block) {
        continue;
      }
      for (size_t ii = 0; ii < block->instrs.len; ii++) {
        MirInstr *instr = &block->instrs.items[ii];
        if (instr->kind == MIR_CALL) {
          MirBuilder builder;
          mir_builder_init(&builder, program, fn);
          mir_call_apply_callee_summary(&builder, instr);
        }
      }
    }
  }
}

// Indirect callers use the consuming ABI. Only direct calls can follow
// an inferred borrow contract.
typedef struct {
  MirFunction *fn;
  bool *indirect;
  size_t count;
} MirCallbackScan;

static bool mir_mark_callback(MirInstr *instr, MirOperand op, void *ctx) {
  (void)instr;
  MirCallbackScan *scan = ctx;
  Type *type = mir_function_value_type(scan->fn, op.value);
  if (op.role == MIR_OPERAND_ROLE_CALLEE || !type || type->kind != T_FN) {
    return true;
  }
  MirInstr *def = mir_function_find_def_instr(scan->fn, op.value);
  if (def && def->kind == MIR_FN_REF && def->data.fn_ref.fn &&
      def->data.fn_ref.fn->id < scan->count) {
    scan->indirect[def->data.fn_ref.fn->id] = true;
  }
  return true;
}

/* Fixed-point inference of parameter ownership modes across the call graph.
   A function's parameters depend on how it uses them, and a call's consume/
   borrow operands depend on the callee's parameter modes, so iterate until
   stable. This turns read-only parameters into borrows, eliminating the
   caller-side dup and the callee-side entry retain/drop for them. */
static void mir_infer_param_uses_program(MirProgram *program) {
  if (!program) {
    return;
  }
  size_t count = program->functions.len;
  bool *indirect = calloc(count, sizeof(*indirect));
  if (!indirect) {
    return;
  }
  for (size_t i = program->imported_functions; i < count; i++) {
    MirFunction *fn = program->functions.items[i];
    MirCallbackScan scan = {fn, indirect, count};
    for (size_t bi = 0; fn && bi < fn->blocks.len; bi++) {
      MirBlock *block = fn->blocks.items[bi];
      for (size_t j = 0; j < block->instrs.len; j++) {
        mir_instr_for_each_operand(&block->instrs.items[j], mir_mark_callback, &scan);
      }
      mir_term_for_each_operand(&block->term, mir_mark_callback, &scan);
    }
  }

  for (int iter = 0; iter < 64; iter++) {
    bool changed = false;
    for (size_t fi = program->imported_functions; fi < program->functions.len; fi++) {
      MirFunction *fn =
          program->functions.items ? program->functions.items[fi] : NULL;
      if (!indirect[fi] && mir_infer_function_param_uses(fn)) {
        changed = true;
      }
    }
    if (changed) {
      mir_reapply_call_summaries(program);
    }
    if (!changed) {
      break;
    }
  }
  free(indirect);
}

void mir_prepare_module(MirProgram *program) {
  if (mir_program_had_error(program)) {
    return;
  }
  mir_resolve_named_extract_fields_program(program);
  mir_infer_param_uses_program(program);
}

void mir_run_passes(MirProgram *program) {
  mir_prepare_module(program);
  if (mir_program_had_error(program)) {
    return;
  }
  // Fusion discovery paused.
  // mir_coro_fusion(program, ylc_config.dump_mir ? stderr : NULL);
  mir_escape_analysis(program);
  if (ylc_config.perceus_rc) {
    mir_perceus_instrumentation(program);
  }
}

void mir_dump_program(MirProgram *program, FILE *stream) {
  if (!program || !stream) {
    return;
  }

  fprintf(stream, "# ylc-mir\n");
  for (size_t i = 0; i < program->functions.len; i++) {
    dump_function(stream, program->functions.items[i]);
  }
}

int mir(Ast *prog, TypeEnv *type_env) {
  MirArena *arena = mir_arena_create();
  if (!arena) {
    return 0;
  }
  ht table;
  MirStackFrame initial_stack_frame;
  mir_stack_frame_init(arena, &table, &initial_stack_frame, NULL);
  MirCtx ctx = {.env = type_env, .frame = &initial_stack_frame};

  MirProgram *program = mir_build_program(arena, prog, &ctx);

  if (!program) {
    mir_arena_destroy(arena);
    return 0;
  }
  if (mir_program_had_error(program)) {
    mir_program_destroy(program);
    mir_arena_destroy(arena);
    return 0;
  }

  mir_run_passes(program);
  if (mir_program_had_error(program)) {
    mir_program_destroy(program);
    mir_arena_destroy(arena);
    return 0;
  }
  if (ylc_config.dump_mir) {
    mir_dump_program(program, stdout);
  }

  mir_program_destroy(program);
  mir_arena_destroy(arena);
  return 1;
}
