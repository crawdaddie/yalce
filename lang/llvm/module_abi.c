#include "module_abi.h"
#include "lowering.h"
#include "types/builtins.h"
#include <llvm-c/Core.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

struct MirNative {
  MirDecoded *decoded;
  MirProgram *program;
  char **functions;
  char **globals;
  MirNative *const *units;
  size_t unit_count;
};

static const char SYMBOL_PREFIX[] = "ylc_module_v1";
typedef enum {
  SYMBOL_FUNCTION = 'f',
  SYMBOL_GLOBAL = 'g',
  SYMBOL_CALLER = 'c',
} NativeSymbolKind;

// Hex components make the name injective, including punctuation and separators.
static char *symbol_name(const char *module, const char *revision,
                          NativeSymbolKind kind, const char *local) {
  static const char digits[] = "0123456789abcdef";
  const char *parts[] = {module, revision, local};
  size_t size = 32;
  for (size_t i = 0; i < 3; i++) {
    size_t n = strlen(parts[i]);
    if (n > (SIZE_MAX - size) / 2) {
      return NULL;
    }
    size += 2 * n;
  }
  char *name = malloc(size);
  if (!name) {
    return NULL;
  }
  char *p = name + sprintf(name, "%s_%c", SYMBOL_PREFIX, kind);
  for (size_t i = 0; i < 3; i++) {
    *p++ = '_';
    for (const unsigned char *s = (const unsigned char *)parts[i]; *s; s++) {
      *p++ = digits[*s >> 4];
      *p++ = digits[*s & 15];
    }
  }
  *p = 0;
  return name;
}

MirUnitStatus mir_native_create(MirDecoded *decoded, const char *revision,
                                 MirNative **out) {
  if (!out) {
    return MIR_UNIT_INVALID;
  }
  *out = NULL;
  const MirUnitView *v = mir_codec_view(decoded);
  if (!v || !mir_codec_program(decoded) || !revision || !*revision) {
    return MIR_UNIT_INVALID;
  }
  MirProgram *program = mir_codec_program(decoded);
  for (size_t i = 0; i < v->dependency_count; i++) {
    const char *identity = v->dependencies[i].module;
    if (!identity || !strcmp(identity, v->identity)) {
      continue;
    }
    size_t module = 0;
    for (; module < program->modules.len; module++) {
      const char *path = program->modules.items[module]->path;
      if (path && !strcmp(path, identity)) {
        break;
      }
    }
    if (module == program->modules.len) {
      return MIR_UNIT_UNSUPPORTED;
    }
  }
  MirNative *n = calloc(1, sizeof(*n));
  if (!n) {
    return MIR_UNIT_NO_MEMORY;
  }
  n->decoded = decoded;
  n->program = mir_codec_program(decoded);
  n->functions = calloc(v->function_count + 1, sizeof(char *));
  n->globals = calloc(v->global_count + 1, sizeof(char *));
  if (!n->functions || !n->globals) {
    mir_native_free(n);
    return MIR_UNIT_NO_MEMORY;
  }
  for (size_t i = 0; i < v->function_count; i++) {
    char index[32];
    snprintf(index, sizeof(index), "%u", v->functions[i].id);
    n->functions[i] = symbol_name(v->identity, revision, SYMBOL_FUNCTION, index);
    if (!n->functions[i]) {
      mir_native_free(n);
      return MIR_UNIT_NO_MEMORY;
    }
  }
  for (size_t i = 0; i < v->global_count; i++) {
    n->globals[i] = symbol_name(v->identity, revision, SYMBOL_GLOBAL, v->globals[i].name);
    if (!n->globals[i]) {
      mir_native_free(n);
      return MIR_UNIT_NO_MEMORY;
    }
  }
  *out = n;
  return MIR_UNIT_OK;
}

MirUnitStatus mir_native_bind(MirNative *n, MirProgram *p) {
  if (!n || !p) {
    return MIR_UNIT_INVALID;
  }
  const MirUnitView *v = mir_codec_view(n->decoded);
  for (size_t i = 0; i < v->function_count; i++) {
    const MirFunction *fn = v->functions[i].source;
    if (fn->id >= p->functions.len || p->functions.items[fn->id] != fn) {
      return MIR_UNIT_INVALID;
    }
  }
  n->program = p;
  return MIR_UNIT_OK;
}

MirUnitStatus mir_native_graph(MirNative *n, MirNative *const *units,
                                size_t count) {
  if (!n || (count && !units)) {
    return MIR_UNIT_INVALID;
  }
  const MirUnitView *view = mir_codec_view(n->decoded);
  for (size_t i = 0; i < view->dependency_count; i++) {
    const char *identity = view->dependencies[i].module;
    if (!identity || !strcmp(identity, view->identity)) {
      continue;
    }
    size_t u = 0;
    for (; u < count; u++) {
      if (units[u] && !strcmp(mir_codec_view(units[u]->decoded)->identity, identity)) {
        break;
      }
    }
    if (u == count) {
      return MIR_UNIT_UNSUPPORTED;
    }
  }
  n->units = units;
  n->unit_count = count;
  return MIR_UNIT_OK;
}

void mir_native_free(MirNative *n) {
  if (!n) {
    return;
  }
  const MirUnitView *v = mir_codec_view(n->decoded);
  for (size_t i = 0; n->functions && i < v->function_count; i++) {
    free(n->functions[i]);
  }
  for (size_t i = 0; n->globals && i < v->global_count; i++) {
    free(n->globals[i]);
  }
  free(n->functions);
  free(n->globals);
  free(n);
}

const char *mir_native_symbol(const MirNative *n, MirUnitRef ref) {
  if (!n) {
    return NULL;
  }
  const MirUnitView *v = mir_codec_view(n->decoded);
  if (!ref.module || strcmp(ref.module, v->identity)) {
    return NULL;
  }
  if (ref.kind == MIR_UNIT_FUNCTION && ref.index < v->function_count) {
    return n->functions[ref.index];
  }
  for (size_t i = 0; ref.kind == MIR_UNIT_GLOBAL && ref.name &&
                     i < v->global_count; i++) {
    if (!strcmp(ref.name, v->globals[i].name)) {
      return n->globals[i];
    }
  }
  return NULL;
}

static bool exported_fn(const MirUnitView *v, size_t index) {
  // Later modules may reuse already materialized generic demands.
  if (index == v->initializer || v->functions[index].source->specialization_of ||
      v->functions[index].source->metadata.trait_method) {
    return true;
  }
  for (size_t i = 0; i < v->export_count; i++) {
    const MirExtPayload *x = &v->exports[i].extension;
    for (size_t j = 0; j < x->function_count; j++) {
      if (x->functions[j] == v->functions[index].source) {
        return true;
      }
    }
    MirUnitRef r = v->exports[i].target;
    if (r.kind == MIR_UNIT_FUNCTION && r.module &&
        !strcmp(r.module, v->identity) && r.index == index) {
      return true;
    }
  }
  // A concrete helper used by a portable template crosses the object boundary.
  const MirFunction *target = v->functions[index].source;
  for (size_t i = 0; i < v->function_count; i++) {
    const MirFunction *fn = v->functions[i].source;
    if (!is_generic(fn->type)) {
      continue;
    }
    for (size_t bi = 0; bi < fn->blocks.len; bi++) {
      MirBlock *b = fn->blocks.items[bi];
      for (size_t ii = 0; ii < b->instrs.len; ii++) {
        MirInstr *in = &b->instrs.items[ii];
        switch (in->kind) {
        case MIR_FN_REF:
          if (in->data.fn_ref.fn == target) {
            return true;
          }
          break;
        case MIR_CONSTRUCT:
          if (in->data.construct.kind == MIR_CONSTRUCT_CLOSURE &&
              in->data.construct.impl_fn == target->id) {
            return true;
          }
          break;
        case MIR_CALL:
        case MIR_CORO_NEW:
        case MIR_CORO_NEXT:
        case MIR_CORO_RESET:
          if (in->data.call.specialized_fn == target) {
            return true;
          }
          break;
        default:
          break;
        }
      }
    }
  }
  return false;
}

static void *copy_items(MirArena *arena, const void *items, size_t bytes) {
  void *copy = mir_arena_alloc(arena, bytes, _Alignof(max_align_t));
  if (copy && bytes) {
    memcpy(copy, items, bytes);
  }
  return copy;
}

static bool copy_uses(MirArena *arena, MirOperandUseVec *uses) {
  uses->cap = uses->len;
  uses->items = copy_items(arena, uses->items, uses->len * sizeof(*uses->items));
  return uses->items != NULL;
}

// Only owner passes write bodies. Remap calls so inference sees local summaries.
static bool copy_body(MirProgram *p, MirFunction *fn) {
  fn->arena = p->arena;
  fn->values.cap = fn->values.len;
  fn->blocks.cap = fn->blocks.len;
  fn->values.items = copy_items(p->arena, fn->values.items,
                                fn->values.len * sizeof(MirValue));
  fn->blocks.items = copy_items(p->arena, fn->blocks.items,
                                fn->blocks.len * sizeof(MirBlock *));
  if (!fn->values.items || !fn->blocks.items ||
      !copy_uses(p->arena, &fn->summary.param_uses)) {
    return false;
  }
  for (size_t i = 0; i < fn->blocks.len; i++) {
    MirBlock *block = copy_items(p->arena, fn->blocks.items[i], sizeof(*block));
    if (!block) {
      return false;
    }
    fn->blocks.items[i] = block;
    MirInstrVec *code = &block->instrs;
    code->cap = code->len;
    code->items = copy_items(p->arena, code->items, code->len * sizeof(MirInstr));
    if (!code->items) {
      return false;
    }
    for (size_t j = 0; j < code->len; j++) {
      MirInstr *in = &code->items[j];
      MirFunction **ref;
      if (in->kind == MIR_FN_REF) {
        ref = &in->data.fn_ref.fn;
      } else if (in->kind == MIR_CALL) {
        if (!copy_uses(p->arena, &in->data.call.operand_uses)) {
          return false;
        }
        ref = &in->data.call.specialized_fn;
      } else {
        continue;
      }
      if (*ref && (*ref)->id < p->functions.len) {
        *ref = p->functions.items[(*ref)->id];
      }
    }
  }
  return true;
}

static MirUnitStatus lower_partition(MirNative *n, MirNativeRole role,
                                     LLVMModuleRef module, LLVMBuilderRef builder,
                                     const char *entry, MirProgram *p) {
  const MirUnitView *v = mir_codec_view(n->decoded);
  size_t count = n->unit_count ? n->unit_count : 1;
  size_t len = p->functions.len;
  p->functions.items = copy_items(p->arena, p->functions.items,
                                  len * sizeof(MirFunction *));
  p->functions.cap = len;
  if (!p->functions.items) {
    return MIR_UNIT_NO_MEMORY;
  }
  // Names and declaration visibility belong to this LLVM module alone.
  for (size_t u = 0; u < count; u++) {
    MirNative *unit = n->unit_count ? n->units[u] : n;
    const MirUnitView *view = mir_codec_view(unit->decoded);
    for (size_t i = 0; i < view->function_count; i++) {
      const MirFunction *src = view->functions[i].source;
      if (src->id >= len || p->functions.items[src->id] != src) {
        return MIR_UNIT_INVALID;
      }
      MirFunction *fn = copy_items(p->arena, src, sizeof(*fn));
      if (!fn) {
        return MIR_UNIT_NO_MEMORY;
      }
      p->functions.items[src->id] = fn;
      fn->name = unit->functions[i];
      if (role == MIR_NATIVE_IMPORT || unit != n) {
        fn->blocks = (MirBlockVec){0};
      }
    }
  }
  MirFunction *top_fn = NULL;
  for (size_t i = 0; i < p->functions.len; i++) {
    MirFunction *fn = p->functions.items[i];
    if (fn->name && !strcmp(fn->name, "$top")) {
      top_fn = fn;
    }
  }
  // Owners need no caller MIR. A void wrapper keeps host entry calls ABI-safe.
  if (!top_fn && role == MIR_NATIVE_OWNER) {
    for (size_t i = 0; i < v->function_count; i++) {
      if (!copy_body(p, p->functions.items[v->functions[i].source->id])) {
        return MIR_UNIT_NO_MEMORY;
      }
    }
    p->build_module = MIR_NO_MODULE;
    top_fn = mir_program_add_function(p, "$top", &t_void, NULL);
    if (!top_fn) {
      return MIR_UNIT_NO_MEMORY;
    }
    MirBuilder wrapper;
    mir_builder_init(&wrapper, p, top_fn);
    MirBlock *block = mir_function_add_block(top_fn, "entry");
    if (!block) {
      return MIR_UNIT_NO_MEMORY;
    }
    mir_builder_position_at_end(&wrapper, block);
    mir_builder_set_return(&wrapper, MIR_NO_VALUE);
    mir_run_passes(p);
    if (p->had_error) {
      return MIR_UNIT_UNSUPPORTED;
    }
  }
  if (!top_fn || !top_fn->blocks.len) {
    return MIR_UNIT_INVALID;
  }
  LLVMValueRef top = lower_mir(p, module, builder);
  if (!top) {
    return MIR_UNIT_UNSUPPORTED;
  }
  // Generated destructors and other lowering helpers belong to this partition.
  for (LLVMValueRef fn = LLVMGetFirstFunction(module); fn; fn = LLVMGetNextFunction(fn)) {
    if (LLVMCountBasicBlocks(fn)) {
      LLVMSetLinkage(fn, LLVMInternalLinkage);
    }
  }
  LLVMSetValueName2(top, entry, strlen(entry));
  LLVMSetLinkage(top, LLVMExternalLinkage);
  for (size_t u = 0; u < count; u++) {
    MirNative *unit = n->unit_count ? n->units[u] : n;
    const MirUnitView *view = mir_codec_view(unit->decoded);
    for (size_t i = 0; i < view->function_count; i++) {
      LLVMValueRef value = LLVMGetNamedFunction(module, unit->functions[i]);
      if (!value) {
        continue;
      }
      LLVMSetLinkage(value, role == MIR_NATIVE_OWNER && unit == n &&
                              LLVMCountBasicBlocks(value) && !exported_fn(view, i)
                              ? LLVMInternalLinkage : LLVMExternalLinkage);
    }
    for (size_t i = 0; i < view->global_count; i++) {
      char *logical = mir_arena_printf(p->arena, "%s:%s", view->identity,
                                       view->globals[i].name);
      LLVMValueRef value = LLVMGetNamedGlobal(module, logical);
      if (!value) {
        continue;
      }
      LLVMSetValueName2(value, unit->globals[i], strlen(unit->globals[i]));
      LLVMSetLinkage(value, LLVMExternalLinkage);
      if (role == MIR_NATIVE_IMPORT || unit != n) {
        LLVMSetInitializer(value, NULL);
      }
    }
  }
  // Caller demands stay private to their demanding object.
  for (size_t i = 0; i < p->functions.len; i++) {
    MirFunction *fn = p->functions.items[i];
    if (i >= len || fn != n->program->functions.items[i] || fn->is_extern ||
        !strcmp(fn->name, "$top")) {
      continue;
    }
    LLVMValueRef value = LLVMGetNamedFunction(module, fn->name);
    if (!value) {
      continue;
    }
    char index[32];
    snprintf(index, sizeof(index), "%u", fn->id);
    char *name = symbol_name(n->functions[v->initializer], entry, SYMBOL_CALLER, index);
    if (!name) {
      return MIR_UNIT_NO_MEMORY;
    }
    LLVMSetValueName2(value, name, strlen(name));
    free(name);
    if (LLVMCountBasicBlocks(value)) {
      LLVMSetLinkage(value, LLVMInternalLinkage);
    }
  }
  return MIR_UNIT_OK;
}

MirUnitStatus mir_native_lower(MirNative *n, MirNativeRole role,
                               LLVMModuleRef module, LLVMBuilderRef builder,
                               const char *entry) {
  if (!n || !module || !builder || !entry || !*entry ||
      (role != MIR_NATIVE_OWNER && role != MIR_NATIVE_IMPORT) ||
      LLVMGetFirstFunction(module) || LLVMGetFirstGlobal(module)) {
    return MIR_UNIT_INVALID;
  }
  if (mir_native_graph(n, n->units, n->unit_count) != MIR_UNIT_OK) {
    return MIR_UNIT_UNSUPPORTED;
  }
  MirProgram local = *n->program;
  local.arena = mir_arena_create();
  if (!local.arena) {
    return MIR_UNIT_NO_MEMORY;
  }
  MirUnitStatus status = lower_partition(n, role, module, builder, entry, &local);
  mir_arena_destroy(local.arena);
  return status;
}

typedef enum { INIT_PENDING, INIT_VISITING, INIT_DONE } InitState;
typedef struct {
  char *key;
  void (*call)(void);
  char **deps;
  size_t count;
  InitState state;
} NativeInit;

struct MirNativeSession {
  NativeInit *items;
  size_t count;
};

MirNativeSession *mir_native_session(void) {
  return calloc(1, sizeof(MirNativeSession));
}

void mir_native_session_free(MirNativeSession *s) {
  if (!s) {
    return;
  }
  for (size_t i = 0; i < s->count; i++) {
    NativeInit *n = &s->items[i];
    free(n->key);
    for (size_t j = 0; j < n->count; j++) {
      free(n->deps[j]);
    }
    free(n->deps);
  }
  free(s->items);
  free(s);
}

static NativeInit *find_init(MirNativeSession *s, const char *key) {
  for (size_t i = 0; i < s->count; i++) {
    if (!strcmp(s->items[i].key, key)) {
      return &s->items[i];
    }
  }
  return NULL;
}

MirUnitStatus mir_native_register(MirNativeSession *s, const char *key,
                                  void (*initializer)(void),
                                  const char *const *deps, size_t count) {
  if (!s || !key || !*key || !initializer || (count && !deps)) {
    return MIR_UNIT_INVALID;
  }
  for (size_t i = 0; i < count; i++) {
    if (!deps[i] || !*deps[i]) {
      return MIR_UNIT_INVALID;
    }
  }
  NativeInit *old = find_init(s, key);
  if (old) {
    if (old->call != initializer || old->count != count) {
      return MIR_UNIT_INVALID;
    }
    for (size_t i = 0; i < count; i++) {
      if (strcmp(old->deps[i], deps[i])) {
        return MIR_UNIT_INVALID;
      }
    }
    return MIR_UNIT_OK;
  }
  NativeInit n = {.key = strdup(key), .call = initializer, .count = count};
  n.deps = calloc(count + 1, sizeof(char *));
  if (!n.key || !n.deps) {
    free(n.key);
    free(n.deps);
    return MIR_UNIT_NO_MEMORY;
  }
  for (size_t i = 0; i < count; i++) {
    n.deps[i] = strdup(deps[i]);
    if (!n.deps[i]) {
      for (size_t j = 0; j < i; j++) {
        free(n.deps[j]);
      }
      free(n.deps);
      free(n.key);
      return MIR_UNIT_NO_MEMORY;
    }
  }
  NativeInit *items = realloc(s->items, (s->count + 1) * sizeof(*items));
  if (!items) {
    for (size_t i = 0; i < count; i++) {
      free(n.deps[i]);
    }
    free(n.deps);
    free(n.key);
    return MIR_UNIT_NO_MEMORY;
  }
  s->items = items;
  s->items[s->count++] = n;
  return MIR_UNIT_OK;
}

// Validate the full dependency graph before any initializer can have effects.
static MirUnitStatus visit_init(MirNativeSession *s, NativeInit *n) {
  if (!n || n->state == INIT_VISITING) {
    return MIR_UNIT_INVALID;
  }
  if (n->state == INIT_DONE) {
    return MIR_UNIT_OK;
  }
  n->state = INIT_VISITING;
  for (size_t i = 0; i < n->count; i++) {
    MirUnitStatus status = visit_init(s, find_init(s, n->deps[i]));
    if (status != MIR_UNIT_OK) {
      n->state = INIT_PENDING;
      return status;
    }
  }
  n->state = INIT_PENDING;
  return MIR_UNIT_OK;
}

static void run_init(MirNativeSession *s, NativeInit *n) {
  if (n->state == INIT_DONE) {
    return;
  }
  for (size_t i = 0; i < n->count; i++) {
    run_init(s, find_init(s, n->deps[i]));
  }
  n->state = INIT_DONE;
  n->call();
}

MirUnitStatus mir_native_init(MirNativeSession *s, const char *key) {
  if (!s || !key) {
    return MIR_UNIT_INVALID;
  }
  NativeInit *n = find_init(s, key);
  MirUnitStatus status = visit_init(s, n);
  if (status == MIR_UNIT_OK) {
    run_init(s, n);
  }
  return status;
}
