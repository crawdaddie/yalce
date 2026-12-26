#include "mir_codec.h"
#include "lib_registry.h"

#include <limits.h>
#include <stdlib.h>
#include <string.h>

// Every scalar is little endian; graph references precede inline definitions.
enum {
  CODEC_MAGIC = 0x52494d59,
  CODEC_VERSION = 4,
  CODEC_MAX_BYTES = 64 * 1024 * 1024,
  CODEC_MAX_ITEMS = 100000,
  // Shared subtypes are visited once per path, so bound traversal separately.
  CODEC_MAX_TYPE_STEPS = 1000000,
  CODEC_MAX_DEPTH = 1024,
  CODEC_INITIAL_CAP = 256,
};
typedef enum { CODEC_WRITE, CODEC_READ } CodecMode;
typedef enum { DECODE_EXECUTION, DECODE_INSPECTION } DecodeMode;
typedef enum { REF_OPTIONAL, REF_REQUIRED } RefPresence;
typedef enum {
  NODE_TYPE = 1,
  NODE_LIST,
  NODE_TRAIT,
  NODE_PRED,
  NODE_ENV
} NodeKind;
typedef struct {
  const void *ptr;
  NodeKind kind;
} GraphNode;
typedef struct {
  int source_id;
  const char *name;
  int fresh_id;
} VarId;
typedef struct {
  const char *name;
  MirUnitRef ref;
} GlobalRef;

struct MirDecoded {
  DecodeMode mode;
  MirArena *arena;
  MirProgram program;
  MirUnitView view;
  GlobalRef *globals;
  size_t global_count;
  size_t function_base;
  MirModuleId module_id;
};

typedef struct {
  CodecMode mode;
  MirUnitStatus status;
  const MirUnit *unit;
  MirDecoded *decoded;
  unsigned char *bytes;
  size_t length, offset, capacity, allocated;
  GraphNode *nodes;
  size_t node_count, node_cap;
  VarId *vars;
  size_t var_count, var_cap;
  unsigned depth;
  size_t type_steps;
} Codec;

static void *codec_alloc(Codec *c, size_t count, size_t size) {
  if (c->status != MIR_UNIT_OK) {
    return NULL;
  }
  if (count > CODEC_MAX_ITEMS || size > CODEC_MAX_BYTES ||
      count > (CODEC_MAX_BYTES - c->allocated) / size) {
    c->status = MIR_UNIT_INVALID;
    return NULL;
  }
  size_t bytes = count * size;
  void *p = mir_arena_alloc(c->decoded->arena, bytes ? bytes : 1,
                            __alignof__(max_align_t));
  if (!p) {
    c->status = MIR_UNIT_NO_MEMORY;
    return NULL;
  }
  memset(p, 0, bytes);
  c->allocated += bytes;
  return p;
}

static void codec_bytes(Codec *c, void *p, size_t n) {
  if (c->status != MIR_UNIT_OK) {
    return;
  }
  if (n > CODEC_MAX_BYTES || c->offset > CODEC_MAX_BYTES - n) {
    c->status = MIR_UNIT_INVALID;
    return;
  }
  if (c->mode == CODEC_READ) {
    if (n > c->length - c->offset) {
      c->status = MIR_UNIT_INVALID;
      return;
    }
    memcpy(p, c->bytes + c->offset, n);
    c->offset += n;
    return;
  }
  if (c->offset + n > c->capacity) {
    size_t cap = c->capacity ? c->capacity : CODEC_INITIAL_CAP;
    while (cap < c->offset + n) {
      cap *= 2;
    }
    unsigned char *bytes = realloc(c->bytes, cap);
    if (!bytes) {
      c->status = MIR_UNIT_NO_MEMORY;
      return;
    }
    c->bytes = bytes;
    c->capacity = cap;
  }
  memcpy(c->bytes + c->offset, p, n);
  c->offset += n;
}

static uint64_t scalar(Codec *c, uint64_t value, unsigned width) {
  unsigned char bytes[8] = {0};
  for (unsigned i = 0; i < width; i++) {
    bytes[i] = value >> (i * CHAR_BIT);
  }
  codec_bytes(c, bytes, width);
  value = 0;
  for (unsigned i = 0; i < width; i++) {
    value |= (uint64_t)bytes[i] << (i * CHAR_BIT);
  }
  return value;
}

static unsigned tag(Codec *c, unsigned value, unsigned maximum) {
  value = scalar(c, value, 4);
  if (value > maximum) {
    c->status = MIR_UNIT_INVALID;
    return 0;
  }
  return value;
}

static size_t count(Codec *c, size_t n) {
  if (n > CODEC_MAX_ITEMS) {
    c->status = MIR_UNIT_INVALID;
    return 0;
  }
  return tag(c, n, CODEC_MAX_ITEMS);
}

static const char *text_field(Codec *c, const char *s) {
  size_t n = s ? strlen(s) + 1 : 0;
  n = count(c, n);
  if (!n || c->status != MIR_UNIT_OK) {
    return NULL;
  }
  if (c->mode == CODEC_WRITE) {
    codec_bytes(c, (void *)s, n);
    return s;
  }
  char *result = codec_alloc(c, n, 1);
  if (!result) {
    return NULL;
  }
  codec_bytes(c, result, n);
  if (result[n - 1] || memchr(result, 0, n - 1)) {
    c->status = MIR_UNIT_INVALID;
  }
  return result;
}

static void *grow_array(Codec *c, void *p, size_t *cap, size_t size) {
  size_t next = *cap ? *cap * 2 : CODEC_INITIAL_CAP;
  void *result = realloc(p, next * size);
  if (!result) {
    c->status = MIR_UNIT_NO_MEMORY;
    return p;
  }
  *cap = next;
  return result;
}

static void *graph(Codec *c, const void *ptr, NodeKind kind);
#define GRAPH(c, field, kind) ((field) = graph((c), (field), (kind)))
#define U32(c, field) ((field) = scalar((c), (field), 4))
#define U64(c, field) ((field) = scalar((c), (field), 8))
#define TAG(c, field, max) ((field) = tag((c), (field), (max)))
#define TEXT(c, field) ((field) = text_field((c), (field)))

// Variable IDs are local to the artifact, independent of inference's counter.
static void variable(Codec *c, Type *t) {
  size_t id = 0;
  if (c->mode == CODEC_WRITE) {
    for (; id < c->var_count; id++) {
      VarId *v = &c->vars[id];
      if (v->source_id == t->data.T_VAR.id &&
          (v->source_id >= 0 || !strcmp(v->name, t->data.T_VAR.name))) {
        break;
      }
    }
  }
  id = count(c, id);
  if (id > c->var_count) {
    c->status = MIR_UNIT_INVALID;
    return;
  }
  if (id == c->var_count) {
    if (c->var_count == c->var_cap) {
      c->vars = grow_array(c, c->vars, &c->var_cap, sizeof(*c->vars));
    }
    if (c->status != MIR_UNIT_OK) {
      return;
    }
    VarId *v = &c->vars[c->var_count++];
    *v = (VarId){.source_id = t->data.T_VAR.id, .name = t->data.T_VAR.name};
    if (c->mode == CODEC_READ) {
      Type *fresh = next_tvar();
      v->fresh_id = fresh->data.T_VAR.id;
      v->name = mir_arena_strdup(c->decoded->arena, fresh->data.T_VAR.name);
    }
  }
  if (c->mode == CODEC_READ) {
    t->data.T_VAR.id = c->vars[id].fresh_id;
    t->data.T_VAR.name = c->vars[id].name;
  }
}

static void type_fields(Codec *c, Type *t) {
  TAG(c, t->kind, T_MODULE);
  TEXT(c, t->alias);
  GRAPH(c, t->implements, NODE_TRAIT);
  GRAPH(c, t->closure_meta, NODE_TYPE);
  TAG(c, t->is_coroutine_instance, 1);
  TAG(c, t->is_recursive_type_ref, 1);
  U32(c, t->scope);
  U32(c, t->yield_boundary);
  U64(c, t->attr);
  if ((t->constructor && !type_core_constructor(t)) ||
      (t->meta && t->kind != T_VAR && t->kind != T_MODULE)) {
    c->status = MIR_UNIT_UNSUPPORTED;
    return;
  }
  switch (t->kind) {
  case T_FN:
    GRAPH(c, t->data.T_FN.from, NODE_TYPE);
    GRAPH(c, t->data.T_FN.to, NODE_TYPE);
    U64(c, t->data.T_FN.attributes);
    break;
  case T_CONS:
  case T_SUM: {
    TEXT(c, t->data.T_CONS.name);
    size_t n = count(c, t->data.T_CONS.num_args);
    unsigned names = tag(c, t->data.T_CONS.names != NULL, 1);
    if (c->mode == CODEC_READ) {
      t->data.T_CONS.num_args = n;
      t->data.T_CONS.args = codec_alloc(c, n, sizeof(Type *));
      t->data.T_CONS.names = names ? codec_alloc(c, n, sizeof(char *)) : NULL;
    }
    for (size_t i = 0; i < n && c->status == MIR_UNIT_OK; i++) {
      Type *arg = t->data.T_CONS.args[i];
      arg = graph(c, arg, NODE_TYPE);
      if (c->mode == CODEC_READ) {
        t->data.T_CONS.args[i] = arg;
      }
      if (names) {
        const char *name = text_field(c, t->data.T_CONS.names[i]);
        if (c->mode == CODEC_READ) {
          t->data.T_CONS.names[i] = name;
        }
      }
    }
    break;
  }
  case T_VAR:
    variable(c, t);
    GRAPH(c, t->meta, NODE_TYPE);
    break;
  case T_RECURSIVE_REF:
    TEXT(c, t->data.T_RECURSIVE_REF.name);
    GRAPH(c, t->data.T_RECURSIVE_REF.decl, NODE_ENV);
    break;
  case T_MODULE: {
    GRAPH(c, t->data.T_MODULE.env, NODE_ENV);
    U32(c, t->data.T_MODULE.size);
    unsigned has_meta = tag(c, t->meta != NULL, 1);
    if (!has_meta || c->status != MIR_UNIT_OK) {
      break;
    }
    ModuleTypeMeta m = c->mode == CODEC_WRITE ? *(ModuleTypeMeta *)t->meta
                                              : (ModuleTypeMeta){0};
    m.num_type_params = count(c, m.num_type_params);
    m.num_value_params = count(c, m.num_value_params);
    unsigned names = tag(c, m.type_param_names != NULL, 1);
    if (c->mode == CODEC_READ) {
      m.type_params = codec_alloc(c, m.num_type_params, sizeof(Type *));
      m.type_param_names =
          names ? codec_alloc(c, m.num_type_params, sizeof(char *)) : NULL;
    }
    for (int i = 0; i < m.num_type_params && c->status == MIR_UNIT_OK; i++) {
      Type *param = graph(c, m.type_params[i], NODE_TYPE);
      if (c->mode == CODEC_READ) {
        m.type_params[i] = param;
      }
      if (names) {
        const char *name = text_field(c, m.type_param_names[i]);
        if (c->mode == CODEC_READ) {
          m.type_param_names[i] = name;
        }
      }
    }
    if (c->mode == CODEC_READ && c->status == MIR_UNIT_OK) {
      t->meta = codec_alloc(c, 1, sizeof(m));
      if (t->meta) {
        *(ModuleTypeMeta *)t->meta = m;
      }
    }
    break;
  }
  default:
    break;
  }
  if (c->mode == CODEC_READ) {
    t->constructor = type_core_constructor(t);
  }
}

static void env_fields(Codec *c, TypeEnv *e) {
  TEXT(c, e->name);
  GRAPH(c, e->type, NODE_TYPE);
  GRAPH(c, e->scheme_vars, NODE_LIST);
  GRAPH(c, e->predicates, NODE_PRED);
  GRAPH(c, e->next, NODE_ENV);
  GRAPH(c, e->generalize_boundary, NODE_ENV);
  TAG(c, e->md.type, BT_TYPE_CONSTRUCTOR);
  switch (e->md.type) {
  case BT_VAR:
    U32(c, e->md.data.VAR.scope);
    U32(c, e->md.data.VAR.yield_boundary_scope);
    break;
  case BT_RECURSIVE_REF:
    U32(c, e->md.data.RECURSIVE_REF.scope);
    break;
  case BT_FN_PARAM:
    U32(c, e->md.data.FN_PARAM.scope);
    break;
  default:
    break;
  }
  U32(c, e->ref_count);
  TAG(c, e->can_generalize, 1);
  TAG(c, e->needs_generalization, 1);
  TAG(c, e->is_opened_var, 1);
  TAG(c, e->is_module_seed, 1);
}

static void pred_fields(Codec *c, Predicate *p) {
  TAG(c, p->kind, PRED_HAS_FIELD);
  GRAPH(c, p->trait, NODE_TRAIT);
  GRAPH(c, p->next, NODE_PRED);
  switch (p->kind) {
  case PRED_TRAIT:
    GRAPH(c, p->data.TRAIT.type, NODE_TYPE);
    GRAPH(c, p->data.TRAIT.params, NODE_LIST);
    break;
  case PRED_COMPARABLE: {
    size_t n = 0;
    if (c->mode == CODEC_WRITE) {
      while (p->data.COMPARABLE.args && p->data.COMPARABLE.args[n]) {
        if (++n >= CODEC_MAX_ITEMS) {
          c->status = MIR_UNIT_INVALID;
          return;
        }
      }
    }
    GRAPH(c, p->data.COMPARABLE.witness, NODE_TYPE);
    n = count(c, n);
    if (c->mode == CODEC_READ) {
      p->data.COMPARABLE.args = codec_alloc(c, n + 1, sizeof(Type *));
    }
    for (size_t i = 0; i < n && c->status == MIR_UNIT_OK; i++) {
      Type *arg = graph(c, p->data.COMPARABLE.args[i], NODE_TYPE);
      if (c->mode == CODEC_READ) {
        p->data.COMPARABLE.args[i] = arg;
      }
    }
    break;
  }
  case PRED_HAS_FIELD:
    GRAPH(c, p->data.HAS_FIELD.record, NODE_TYPE);
    GRAPH(c, p->data.HAS_FIELD.field_type, NODE_TYPE);
    TEXT(c, p->data.HAS_FIELD.field_name);
    U32(c, p->data.HAS_FIELD.field_index);
    break;
  }
}

static void *graph(Codec *c, const void *ptr, NodeKind kind) {
  if (c->status != MIR_UNIT_OK) {
    return NULL;
  }
  size_t id = 0;
  if (c->mode == CODEC_WRITE && ptr) {
    for (; id < c->node_count; id++) {
      if (c->nodes[id].ptr == ptr && c->nodes[id].kind == kind) {
        break;
      }
    }
    id++;
  }
  id = count(c, id);
  if (!id || c->status != MIR_UNIT_OK) {
    return NULL;
  }
  if (id <= c->node_count) {
    if (c->nodes[id - 1].kind != kind) {
      c->status = MIR_UNIT_INVALID;
      return NULL;
    }
    return (void *)c->nodes[id - 1].ptr;
  }
  if (id != c->node_count + 1 || ++c->depth > CODEC_MAX_DEPTH) {
    c->status = MIR_UNIT_INVALID;
    return NULL;
  }
  unsigned wire_kind = tag(c, kind, NODE_ENV);
  if (wire_kind != kind) {
    c->status = MIR_UNIT_INVALID;
    return NULL;
  }
  if (c->node_count == c->node_cap) {
    c->nodes = grow_array(c, c->nodes, &c->node_cap, sizeof(*c->nodes));
  }
  if (c->status != MIR_UNIT_OK) {
    return NULL;
  }
  size_t size = kind == NODE_TYPE    ? sizeof(Type)
                : kind == NODE_LIST  ? sizeof(TypeList)
                : kind == NODE_TRAIT ? sizeof(TypeClass)
                : kind == NODE_PRED  ? sizeof(Predicate)
                                     : sizeof(TypeEnv);
  void *result = c->mode == CODEC_READ ? codec_alloc(c, 1, size) : (void *)ptr;
  if (!result) {
    return NULL;
  }
  c->nodes[c->node_count++] = (GraphNode){result, kind};
  // Copy before writing so traversal never mutates borrowed compiler state.
  switch (kind) {
  case NODE_TYPE: {
    Type v = *(Type *)result;
    type_fields(c, &v);
    if (c->mode == CODEC_READ) {
      *(Type *)result = v;
    }
    break;
  }
  case NODE_LIST: {
    TypeList v = *(TypeList *)result;
    GRAPH(c, v.type, NODE_TYPE);
    GRAPH(c, v.next, NODE_LIST);
    if (c->mode == CODEC_READ) {
      *(TypeList *)result = v;
    }
    break;
  }
  case NODE_TRAIT: {
    TypeClass v = *(TypeClass *)result;
    TEXT(c, v.name);
    uint64_t rank;
    memcpy(&rank, &v.rank, sizeof(rank));
    U64(c, rank);
    memcpy(&v.rank, &rank, sizeof(rank));
    GRAPH(c, v.module, NODE_TYPE);
    GRAPH(c, v.params, NODE_LIST);
    GRAPH(c, v.next, NODE_TRAIT);
    if (c->mode == CODEC_READ) {
      *(TypeClass *)result = v;
    }
    break;
  }
  case NODE_PRED: {
    Predicate v = *(Predicate *)result;
    pred_fields(c, &v);
    if (c->mode == CODEC_READ) {
      *(Predicate *)result = v;
    }
    break;
  }
  case NODE_ENV: {
    TypeEnv v = *(TypeEnv *)result;
    env_fields(c, &v);
    if (c->mode == CODEC_READ) {
      *(TypeEnv *)result = v;
    }
    break;
  }
  }
  c->depth--;
  return result;
}

static void ref_fields(Codec *c, MirUnitRef *r) {
  TAG(c, r->kind, MIR_UNIT_EXTENSION);
  TEXT(c, r->module);
  TEXT(c, r->name);
  U32(c, r->index);
  bool has_module = r->module && *r->module;
  bool has_name = r->name && *r->name;
  if ((r->kind == MIR_UNIT_FUNCTION &&
       (!has_module || r->index >= CODEC_MAX_ITEMS)) ||
      (r->kind == MIR_UNIT_GLOBAL && (!has_module || !has_name)) ||
      ((r->kind == MIR_UNIT_EXTERN || r->kind == MIR_UNIT_BUILTIN) &&
       !has_name) ||
      (r->kind == MIR_UNIT_MODULE && !has_module)) {
    c->status = MIR_UNIT_INVALID;
  }
  const MirUnitView *v =
      c->mode == CODEC_READ ? &c->decoded->view : mir_unit_view(c->unit);
  if (r->kind == MIR_UNIT_FUNCTION && r->module && v->identity &&
      !strcmp(r->module, v->identity) && r->index >= v->function_count) {
    c->status = MIR_UNIT_INVALID;
  }
}

// Compiler type walkers expect structural trees; recursion uses named refs.
static bool type_shape(Codec *c, const Type *t, const Type **path,
                       size_t depth) {
  if (!t) {
    return true;
  }
  if (depth >= CODEC_MAX_DEPTH || ++c->type_steps > CODEC_MAX_TYPE_STEPS) {
    return false;
  }
  for (size_t i = 0; i < depth; i++) {
    if (path[i] == t) {
      return false;
    }
  }
  path[depth++] = t;
  if (!type_shape(c, t->closure_meta, path, depth)) {
    return false;
  }
  switch (t->kind) {
  case T_FN:
    return t->data.T_FN.from && t->data.T_FN.to &&
           type_shape(c, t->data.T_FN.from, path, depth) &&
           type_shape(c, t->data.T_FN.to, path, depth);
  case T_CONS:
  case T_SUM:
    if (!t->data.T_CONS.name) {
      return false;
    }
    for (int i = 0; i < t->data.T_CONS.num_args; i++) {
      if (!t->data.T_CONS.args[i] ||
          !type_shape(c, t->data.T_CONS.args[i], path, depth)) {
        return false;
      }
    }
    return true;
  case T_VAR:
    return t->data.T_VAR.name && type_shape(c, t->meta, path, depth);
  case T_RECURSIVE_REF:
    return t->data.T_RECURSIVE_REF.name && t->data.T_RECURSIVE_REF.decl;
  default:
    return true;
  }
}

// Destination IDs come from the dependency graph, never serialized process IDs.
static MirModuleId resolve_module(Codec *c, const char *identity) {
  if (c->status != MIR_UNIT_OK) {
    return MIR_NO_MODULE;
  }

  MirDecoded *d = c->decoded;
  if (identity && !strcmp(identity, d->view.identity)) {
    return d->module_id;
  }
  if (d->mode == DECODE_INSPECTION) {
    return MIR_NO_MODULE;
  }
  for (size_t i = 0; identity && i < d->program.modules.len; i++) {
    MirModule *m = d->program.modules.items[i];
    if (m->path && !strcmp(m->path, identity)) {
      return m->id;
    }
  }
  c->status = MIR_UNIT_UNSUPPORTED;
  return MIR_NO_MODULE;
}

static MirFunction *resolve_fn(Codec *c, MirUnitRef r, Type *type) {
  if (c->status != MIR_UNIT_OK || r.kind == MIR_UNIT_NONE) {
    return NULL;
  }
  MirProgram *p = &c->decoded->program;
  if (r.kind == MIR_UNIT_FUNCTION &&
      !strcmp(r.module, c->decoded->view.identity)) {
    return p->functions.items[c->decoded->function_base + r.index];
  }
  if (r.kind == MIR_UNIT_FUNCTION) {
    if (c->decoded->mode == DECODE_INSPECTION) {
      return NULL;
    }

    MirModuleId owner = resolve_module(c, r.module);
    unsigned local = 0;
    for (size_t i = 0; c->status == MIR_UNIT_OK && i < p->functions.len; i++) {
      MirFunction *fn = p->functions.items[i];
      if (!fn->is_extern && fn->materialization_module == owner &&
          local++ == r.index) {
        return fn;
      }
    }
    c->status = MIR_UNIT_UNSUPPORTED;
    return NULL;
  }
  if (r.kind != MIR_UNIT_EXTERN) {
    c->status = MIR_UNIT_UNSUPPORTED;
    return NULL;
  }
  const Type *path[CODEC_MAX_DEPTH];
  if (!type || !type_shape(c, type, path, 0)) {
    c->status = MIR_UNIT_INVALID;
    return NULL;
  }
  for (size_t i = 0; i < p->functions.len; i++) {
    MirFunction *fn = p->functions.items[i];
    if (!fn->is_extern || !fn->name || strcmp(fn->name, r.name)) {
      continue;
    }
    // One C symbol may accept differently typed function pointers (e.g.
    // kernels).
    if (types_equal(fn->type, type)) {
      return fn;
    }
  }
  if (p->functions.len >= CODEC_MAX_ITEMS) {
    c->status = MIR_UNIT_INVALID;
    return NULL;
  }
  MirFunction *fn = mir_program_add_extern_function(p, r.name, type, NULL);
  if (!fn) {
    c->status = MIR_UNIT_NO_MEMORY;
  }
  return fn;
}

static MirFunction *function_ref(Codec *c, MirFunction *fn,
                                 RefPresence presence) {
  if (c->status != MIR_UNIT_OK) {
    return NULL;
  }
  MirUnitRef ref = {0};
  Type *type = fn ? fn->type : NULL;
  if (c->mode == CODEC_WRITE && fn) {
    c->status = mir_unit_fn_ref(c->unit, fn, &ref);
  }
  ref_fields(c, &ref);
  if (c->status == MIR_UNIT_OK && presence == REF_REQUIRED &&
      ref.kind == MIR_UNIT_NONE) {
    c->status = MIR_UNIT_INVALID;
  }
  GRAPH(c, type, NODE_TYPE);
  return c->mode == CODEC_READ ? resolve_fn(c, ref, type) : fn;
}

static void value_vec(Codec *c, MirValueIdVec *v) {
  size_t n = count(c, v->len);
  if (c->mode == CODEC_READ) {
    v->items = codec_alloc(c, n, sizeof(*v->items));
    v->len = v->cap = n;
  }
  for (size_t i = 0; i < n && c->status == MIR_UNIT_OK; i++) {
    unsigned value = scalar(c, v->items[i], 4);
    if (c->mode == CODEC_READ) {
      v->items[i] = value;
    }
  }
}

static void use_vec(Codec *c, MirOperandUseVec *v) {
  size_t n = count(c, v->len);
  if (c->mode == CODEC_READ) {
    v->items = codec_alloc(c, n, sizeof(*v->items));
    v->len = v->cap = n;
  }
  for (size_t i = 0; i < n && c->status == MIR_UNIT_OK; i++) {
    unsigned use = tag(c, v->items[i], MIR_OPERAND_USE_CONSUME);
    if (c->mode == CODEC_READ) {
      v->items[i] = use;
    }
  }
}

static void constant(Codec *c, MirConst *v) {
  TAG(c, v->kind, MIR_CONST_KIND_UNDEF);
  switch (v->kind) {
  case MIR_CONST_KIND_INT:
    U32(c, v->as.int_value);
    break;
  case MIR_CONST_KIND_UINT64:
    U64(c, v->as.uint64_value);
    break;
  case MIR_CONST_KIND_CHAR:
    v->as.char_value = scalar(c, v->as.char_value, 1);
    break;
  case MIR_CONST_KIND_BOOL:
    TAG(c, v->as.bool_value, 1);
    break;
  case MIR_CONST_KIND_FLOAT: {
    uint32_t bits;
    memcpy(&bits, &v->as.float_value, sizeof(bits));
    U32(c, bits);
    memcpy(&v->as.float_value, &bits, sizeof(bits));
    break;
  }
  case MIR_CONST_KIND_DOUBLE: {
    uint64_t bits;
    memcpy(&bits, &v->as.double_value, sizeof(bits));
    U64(c, bits);
    memcpy(&v->as.double_value, &bits, sizeof(bits));
    break;
  }
  case MIR_CONST_KIND_STRING: {
    size_t n = count(c, v->as.string_value.len);
    if (c->mode == CODEC_READ) {
      v->as.string_value.chars = codec_alloc(c, n + 1, 1);
      v->as.string_value.len = n;
    }
    if (c->status == MIR_UNIT_OK) {
      codec_bytes(c, (void *)v->as.string_value.chars, n);
    }
    break;
  }
  default:
    break;
  }
}

static void global_ref(Codec *c, MirOp *op) {
  if (c->status != MIR_UNIT_OK) {
    return;
  }
  MirUnitRef ref = {0};
  if (c->mode == CODEC_WRITE) {
    c->status = mir_unit_global_ref(c->unit, op, &ref);
  }
  ref_fields(c, &ref);
  if (c->status != MIR_UNIT_OK || c->mode == CODEC_WRITE) {
    return;
  }
  if (ref.kind != MIR_UNIT_GLOBAL) {
    c->status = MIR_UNIT_INVALID;
    return;
  }
  MirDecoded *d = c->decoded;
  if (d->global_count >= CODEC_MAX_ITEMS) {
    c->status = MIR_UNIT_INVALID;
    return;
  }
  GlobalRef *refs = realloc(d->globals, (d->global_count + 1) * sizeof(*refs));
  if (!refs) {
    c->status = MIR_UNIT_NO_MEMORY;
    return;
  }
  d->globals = refs;
  op->global_name = mir_arena_printf(d->arena, "%s:%s", ref.module, ref.name);
  refs[d->global_count++] = (GlobalRef){.name = op->global_name, .ref = ref};
  op->global_slot = -1;
}

static void instr_fields(Codec *c, MirInstr *v) {
  TAG(c, v->kind, MIR_CORO_RESET);
  U32(c, v->result);
  GRAPH(c, v->type, NODE_TYPE);
  switch (v->kind) {
  case MIR_CONST:
    constant(c, &v->data.const_value);
    break;
  case MIR_OP: {
    MirOp *o = &v->data.op;
    TAG(c, o->kind, MIR_OP_KIND_STRING_ADD);
    TAG(c, o->argc, 3);
    for (unsigned i = 0; i < o->argc; i++) {
      U32(c, o->operands[i]);
    }
    TAG(c, o->primitive, MIR_OP_FMOD);
    GRAPH(c, o->from_type, NODE_TYPE);
    GRAPH(c, o->to_type, NODE_TYPE);
    U32(c, o->constructor_index);
    TEXT(c, o->constructor_name);
    if (o->kind == MIR_OP_KIND_GLOBAL_LOAD ||
        o->kind == MIR_OP_KIND_GLOBAL_STORE) {
      global_ref(c, o);
    }
    if (o->kind == MIR_OP_KIND_SIZEOF || o->kind == MIR_OP_KIND_DLOPEN) {
      c->status = MIR_UNIT_UNSUPPORTED;
    }
    break;
  }
  case MIR_PHI: {
    MirPhiIncomingVec *p = &v->data.phi.incoming;
    size_t n = count(c, p->len);
    if (c->mode == CODEC_READ) {
      p->items = codec_alloc(c, n, sizeof(*p->items));
      p->len = p->cap = n;
    }
    for (size_t i = 0; i < n && c->status == MIR_UNIT_OK; i++) {
      MirPhiIncoming incoming = p->items[i];
      U32(c, incoming.block);
      U32(c, incoming.value);
      if (c->mode == CODEC_READ) {
        p->items[i] = incoming;
      }
    }
    break;
  }
  case MIR_EXTRACT: {
    MirExtract *e = &v->data.extract;
    TAG(c, e->kind, MIR_EXTRACT_CLOSURE_ENV);
    U32(c, e->value);
    U32(c, e->index_value);
    e->index = count(c, e->index);
    TEXT(c, e->name);
    GRAPH(c, e->constructor_type, NODE_TYPE);
    U32(c, e->constructor_index);
    TEXT(c, e->constructor_name);
    break;
  }
  case MIR_CONSTRUCT: {
    MirConstruct *o = &v->data.construct;
    TAG(c, o->kind, MIR_CONSTRUCT_CLOSURE);
    value_vec(c, &o->items);
    for (unsigned i = 0; i < 3; i++) {
      U32(c, o->operands[i]);
    }
    GRAPH(c, o->constructor_type, NODE_TYPE);
    U32(c, o->constructor_index);
    TEXT(c, o->constructor_name);
    MirFunction *impl = NULL;
    if (c->mode == CODEC_WRITE && o->impl_fn != MIR_NO_FUNCTION &&
        o->kind == MIR_CONSTRUCT_CLOSURE) {
      impl = (MirFunction *)mir_unit_function(c->unit, o->impl_fn);
      if (!impl) {
        c->status = MIR_UNIT_UNSUPPORTED;
      }
    }
    impl = function_ref(c, impl, REF_OPTIONAL);
    o->impl_fn = impl ? impl->id : MIR_NO_FUNCTION;
    TEXT(c, o->impl_name);
    U32(c, o->reuse_token);
    break;
  }
  case MIR_FN_REF:
    v->data.fn_ref.fn = function_ref(c, v->data.fn_ref.fn, REF_REQUIRED);
    TEXT(c, v->data.fn_ref.name);
    break;
  case MIR_CALL:
  case MIR_CORO_NEW:
  case MIR_CORO_NEXT:
  case MIR_CORO_RESET:
    U32(c, v->data.call.callee);
    TEXT(c, v->data.call.builtin_name);
    const MirExtProvider *provider = mir_ext_builtin(v->data.call.builtin);
    const char *provider_name = provider ? provider->name : NULL;
    unsigned provider_version = provider ? provider->version : 0;
    TEXT(c, provider_name);
    U32(c, provider_version);
    if ((!provider_name && provider_version) ||
        (provider_name && (!provider_version || !v->data.call.builtin_name))) {
      c->status = MIR_UNIT_INVALID;
    }
    GRAPH(c, v->data.call.callee_type, NODE_TYPE);
    TEXT(c, v->data.call.specialized_name);
    v->data.call.specialized_fn =
        function_ref(c, v->data.call.specialized_fn, REF_OPTIONAL);
    value_vec(c, &v->data.call.operands);
    use_vec(c, &v->data.call.operand_uses);
    if (c->mode == CODEC_READ && c->decoded->mode == DECODE_EXECUTION &&
        v->data.call.builtin_name) {
      MirBuiltinSymbol *b =
          ht_get(&c->decoded->program.builtins, v->data.call.builtin_name);
      const MirExtProvider *expected =
          mir_ext_find(provider_name, provider_version);
      if (!b || b->data ||
          (provider_name ? !expected || mir_ext_builtin(b) != expected
                         : b->kind != MIR_BUILTIN_SYMBOL_CORE)) {
        c->status = MIR_UNIT_UNSUPPORTED;
      }
      v->data.call.builtin = b;
    }
    break;
  }
}

static void term_fields(Codec *c, MirTerminator *t) {
  TAG(c, t->kind, MIR_TERM_TAIL_CALL);
  U32(c, t->value);
  U32(c, t->cond);
  U32(c, t->target);
  U32(c, t->then_block);
  U32(c, t->else_block);
  value_vec(c, &t->args);
}

static void function_fields(Codec *c, MirFunction *f) {
  TEXT(c, f->name);
  GRAPH(c, f->type, NODE_TYPE);
  GRAPH(c, f->specialization_type, NODE_TYPE);
  TAG(c, f->metadata.coro_op, MIR_CORO_OP_ZIP);
  TAG(c, f->metadata.skip_rc_markers, 1);
  TAG(c, f->metadata.trait_method, 1);
  TAG(c, f->summary.result, MIR_RESULT_BORROWED);
  use_vec(c, &f->summary.param_uses);
  size_t n = count(c, f->params.len);
  if (c->mode == CODEC_READ) {
    f->params.items = codec_alloc(c, n, sizeof(MirParam));
    f->params.len = f->params.cap = n;
  }
  for (size_t i = 0; i < n && c->status == MIR_UNIT_OK; i++) {
    MirParam p = f->params.items[i];
    U32(c, p.value);
    TEXT(c, p.name);
    GRAPH(c, p.type, NODE_TYPE);
    if (c->mode == CODEC_READ) {
      f->params.items[i] = p;
    }
  }
  n = count(c, f->values.len);
  if (c->mode == CODEC_READ) {
    f->values.items = codec_alloc(c, n, sizeof(MirValue));
    f->values.len = f->values.cap = n;
  }
  for (size_t i = 0; i < n && c->status == MIR_UNIT_OK; i++) {
    MirValue v = f->values.items[i];
    U32(c, v.id);
    GRAPH(c, v.type, NODE_TYPE);
    if (c->mode == CODEC_READ) {
      f->values.items[i] = v;
    }
  }
  n = count(c, f->blocks.len);
  if (c->mode == CODEC_READ) {
    f->blocks.items = codec_alloc(c, n, sizeof(MirBlock *));
    f->blocks.len = f->blocks.cap = n;
  }
  for (size_t i = 0; i < n && c->status == MIR_UNIT_OK; i++) {
    MirBlock *target = c->mode == CODEC_READ
                           ? codec_alloc(c, 1, sizeof(MirBlock))
                           : f->blocks.items[i];
    if (!target) {
      break;
    }
    MirBlock b = *target;
    U32(c, b.id);
    TEXT(c, b.name);
    size_t ni = count(c, b.instrs.len);
    if (c->mode == CODEC_READ) {
      b.instrs.items = codec_alloc(c, ni, sizeof(MirInstr));
      b.instrs.len = b.instrs.cap = ni;
    }
    for (size_t j = 0; j < ni && c->status == MIR_UNIT_OK; j++) {
      MirInstr instr = b.instrs.items[j];
      instr_fields(c, &instr);
      if (c->mode == CODEC_READ) {
        b.instrs.items[j] = instr;
      }
    }
    term_fields(c, &b.term);
    if (c->mode == CODEC_READ) {
      *target = b;
      f->blocks.items[i] = target;
    }
  }
}

static void *arena_ht_alloc(void *ctx, size_t size, size_t align) {
  return mir_arena_alloc(ctx, size, align);
}

static void unit_fields(Codec *c, MirUnitView *v) {
  TEXT(c, v->identity);
  if (c->status != MIR_UNIT_OK) {
    return;
  }
  if (!v->identity || !*v->identity) {
    c->status = MIR_UNIT_INVALID;
    return;
  }

  if (c->mode == CODEC_READ) {
    for (size_t i = 0; i < c->decoded->program.modules.len; i++) {
      const char *path = c->decoded->program.modules.items[i]->path;
      if (path && v->identity && !strcmp(path, v->identity)) {
        c->status = MIR_UNIT_INVALID;
        return;
      }
    }
  }
  size_t operators = count(c, v->operator_count);
  if (c->mode == CODEC_READ) {
    v->operator_count = operators;
    v->operators = codec_alloc(c, operators, sizeof(*v->operators));
  }
  for (size_t i = 0; i < operators && c->status == MIR_UNIT_OK; i++) {
    TEXT(c, v->operators[i]);
    if (!v->operators[i] || !*v->operators[i]) {
      c->status = MIR_UNIT_INVALID;
    }
  }
  U32(c, v->initializer);
  size_t n = count(c, v->function_count);
  if (c->mode == CODEC_READ) {
    if (n > CODEC_MAX_ITEMS - c->decoded->function_base) {
      c->status = MIR_UNIT_INVALID;
      return;
    }
    v->function_count = n;
    v->functions = codec_alloc(c, n, sizeof(MirUnitFunction));
    c->decoded->view = *v;
    // Allocate all function shells before bodies to support mutual recursion.
    for (size_t i = 0; i < n && c->status == MIR_UNIT_OK; i++) {
      if (!mir_program_add_function(&c->decoded->program, NULL, NULL, NULL)) {
        c->status = MIR_UNIT_NO_MEMORY;
      }
    }
  }
  for (size_t i = 0; i < n && c->status == MIR_UNIT_OK; i++) {
    MirUnitFunction e = v->functions[i];
    U32(c, e.id);
    ref_fields(c, &e.definition);
    ref_fields(c, &e.template_ref);
    MirFunction *target =
        c->mode == CODEC_READ
            ? c->decoded->program.functions.items[c->decoded->function_base + i]
            : (MirFunction *)e.source;
    MirFunction f = *target;
    function_fields(c, &f);
    if (c->mode == CODEC_READ) {
      f.specialization_of = resolve_fn(c, e.template_ref, f.type);
      f.definition_module = resolve_module(c, e.definition.module);
      f.materialization_module = c->decoded->module_id;
      *target = f;
      e.source = target;
      ((MirUnitFunction *)v->functions)[i] = e;
    }
  }
  n = count(c, v->export_count);
  if (c->mode == CODEC_READ) {
    v->exports = codec_alloc(c, n, sizeof(MirUnitExport));
    v->export_count = n;
  }
  for (size_t i = 0; i < n && c->status == MIR_UNIT_OK; i++) {
    MirUnitExport e = v->exports[i];
    TEXT(c, e.name);
    TEXT(c, e.scope);
    ref_fields(c, &e.target);
    GRAPH(c, e.type, NODE_TYPE);
    GRAPH(c, e.scheme, NODE_ENV);
    if (e.target.kind == MIR_UNIT_EXTENSION) {
      MirExtPayload *x = &e.extension;
      TEXT(c, x->provider);
      U32(c, x->version);
      size_t words = count(c, x->word_count);
      size_t strings = count(c, x->string_count);
      size_t functions = count(c, x->function_count);
      if (c->mode == CODEC_READ) {
        x->word_count = words;
        x->string_count = strings;
        x->function_count = functions;
        x->words = codec_alloc(c, words, sizeof(*x->words));
        x->strings = codec_alloc(c, strings, sizeof(*x->strings));
        x->functions = codec_alloc(c, functions, sizeof(*x->functions));
      }
      for (size_t j = 0; j < words && c->status == MIR_UNIT_OK; j++) {
        U32(c, x->words[j]);
      }
      for (size_t j = 0; j < strings && c->status == MIR_UNIT_OK; j++) {
        TEXT(c, x->strings[j]);
      }
      for (size_t j = 0; j < functions && c->status == MIR_UNIT_OK; j++) {
        x->functions[j] = function_ref(c, x->functions[j], REF_REQUIRED);
      }
      if (!x->provider || !x->version) {
        c->status = MIR_UNIT_INVALID;
      }
    }
    if (c->mode == CODEC_READ) {
      ((MirUnitExport *)v->exports)[i] = e;
    }
  }
  n = count(c, v->global_count);
  if (c->mode == CODEC_READ) {
    v->globals = codec_alloc(c, n, sizeof(MirUnitGlobal));
    v->global_count = n;
  }
  for (size_t i = 0; i < n && c->status == MIR_UNIT_OK; i++) {
    MirUnitGlobal g = v->globals[i];
    TEXT(c, g.name);
    GRAPH(c, g.type, NODE_TYPE);
    if (c->mode == CODEC_READ) {
      ((MirUnitGlobal *)v->globals)[i] = g;
    }
  }
  n = count(c, v->dependency_count);
  if (c->mode == CODEC_READ) {
    v->dependencies = codec_alloc(c, n, sizeof(MirUnitRef));
    v->dependency_count = n;
  }
  for (size_t i = 0; i < n && c->status == MIR_UNIT_OK; i++) {
    MirUnitRef r = v->dependencies[i];
    ref_fields(c, &r);
    if (c->mode == CODEC_READ) {
      ((MirUnitRef *)v->dependencies)[i] = r;
    }
  }
}

static bool valid_operand(MirInstr *instr, MirOperand op, void *ctx) {
  const MirFunction *fn = ctx;
  if (instr && instr->kind >= MIR_CALL && op.role == MIR_OPERAND_ROLE_CALLEE &&
      op.value == MIR_NO_VALUE && instr->data.call.builtin_name) {
    return true;
  }
  return op.value < fn->values.len;
}

static bool valid_function(const MirFunction *f) {
  if (!f->name || !f->type || !f->blocks.len) {
    return false;
  }
  for (size_t i = 0; i < f->params.len; i++) {
    if (f->params.items[i].value >= f->values.len || !f->params.items[i].type) {
      return false;
    }
  }
  for (size_t i = 0; i < f->values.len; i++) {
    if (f->values.items[i].id != i) {
      return false;
    }
  }
  for (size_t i = 0; i < f->blocks.len; i++) {
    MirBlock *b = f->blocks.items[i];
    if (!b || b->id != i) {
      return false;
    }
    for (size_t j = 0; j < b->instrs.len; j++) {
      MirInstr *v = &b->instrs.items[j];
      if ((v->result != MIR_NO_VALUE && v->result >= f->values.len) ||
          !mir_instr_for_each_operand(v, valid_operand, (void *)f)) {
        return false;
      }
      if (v->kind == MIR_PHI) {
        for (size_t k = 0; k < v->data.phi.incoming.len; k++) {
          if (v->data.phi.incoming.items[k].block >= f->blocks.len) {
            return false;
          }
        }
      }
      if (v->kind >= MIR_CALL && v->data.call.operand_uses.len &&
          v->data.call.operand_uses.len != v->data.call.operands.len) {
        return false;
      }
    }
    MirTerminator *t = &b->term;
    if (t->kind == MIR_TERM_NONE) {
      return false;
    }
    if (!mir_term_for_each_operand(t, valid_operand, (void *)f)) {
      return false;
    }
    if ((t->kind == MIR_TERM_BR || t->kind == MIR_TERM_YIELD ||
         t->kind == MIR_TERM_CORO_RESTART) &&
        t->target >= f->blocks.len) {
      return false;
    }
    if (t->kind == MIR_TERM_COND &&
        (t->then_block >= f->blocks.len || t->else_block >= f->blocks.len)) {
      return false;
    }
  }
  return true;
}

// Every execution reference must resolve before the new unit is published.
static bool validate_ref(Codec *c, const MirUnitView *view, MirUnitRef ref) {
  if (c->mode != CODEC_READ || c->decoded->mode == DECODE_INSPECTION ||
      !ref.module) {
    return true;
  }
  MirModuleId module = resolve_module(c, ref.module);
  if (c->status != MIR_UNIT_OK) {
    return false;
  }
  if (ref.kind == MIR_UNIT_FUNCTION) {
    return resolve_fn(c, ref, NULL) != NULL;
  }
  if (ref.kind != MIR_UNIT_GLOBAL) {
    return true;
  }
  if (module == c->decoded->module_id) {
    for (size_t i = 0; i < view->global_count; i++) {
      if (!strcmp(ref.name, view->globals[i].name)) {
        return true;
      }
    }
    return false;
  }
  MirSymbol *symbol =
      ht_get(&c->decoded->program.modules.items[module]->exports, ref.name);
  return symbol && symbol->kind == MIR_SYMBOL_GLOBAL;
}

static bool validate(Codec *c, const MirUnitView *v) {
  if (v->initializer >= v->function_count) {
    return false;
  }
  for (size_t i = 0; i < v->function_count; i++) {
    const MirUnitFunction *f = &v->functions[i];
    if (f->id != i || !valid_function(f->source) ||
        f->definition.kind != MIR_UNIT_FUNCTION ||
        !validate_ref(c, v, f->definition)) {
      return false;
    }

    const MirFunction *parent = f->source;
    for (size_t depth = 0; parent;
         depth++, parent = parent->specialization_of) {
      if (depth >= CODEC_MAX_ITEMS) {
        return false;
      }
    }
  }
  for (size_t i = 0; i < v->export_count; i++) {
    const MirUnitExport *e = &v->exports[i];
    if (!e->name || !e->type || !e->scheme || !validate_ref(c, v, e->target) ||
        (i && (strcmp(v->exports[i - 1].scope ? v->exports[i - 1].scope : "",
                      e->scope ? e->scope : "") > 0 ||
               (!strcmp(v->exports[i - 1].scope ? v->exports[i - 1].scope : "",
                        e->scope ? e->scope : "") &&
                strcmp(v->exports[i - 1].name, e->name) >= 0)))) {
      return false;
    }
    if (e->target.kind != MIR_UNIT_FUNCTION &&
        e->target.kind != MIR_UNIT_EXTERN &&
        e->target.kind != MIR_UNIT_GLOBAL && e->target.kind != MIR_UNIT_TYPE &&
        e->target.kind != MIR_UNIT_MODULE &&
        e->target.kind != MIR_UNIT_EXTENSION) {
      c->status = MIR_UNIT_UNSUPPORTED;
      return false;
    }
  }
  for (size_t i = 0; i < v->global_count; i++) {
    if (!v->globals[i].name || !v->globals[i].type) {
      return false;
    }
  }
  for (size_t i = 0; i < v->dependency_count; i++) {
    const MirUnitRef *r = &v->dependencies[i];
    if (!validate_ref(c, v, *r)) {
      return false;
    }
    if (r->kind == MIR_UNIT_BUILTIN && c->mode == CODEC_READ &&
        c->decoded->mode == DECODE_EXECUTION &&
        !ht_get(&c->decoded->program.builtins, r->name)) {
      c->status = MIR_UNIT_UNSUPPORTED;
      return false;
    }
  }
  for (size_t i = 0; c->mode == CODEC_READ && i < c->decoded->global_count;
       i++) {
    const MirUnitRef *r = &c->decoded->globals[i].ref;
    if (!validate_ref(c, v, *r)) {
      return false;
    }
    if (strcmp(r->module, v->identity)) {
      continue;
    }
    size_t j = 0;
    for (; j < v->global_count; j++) {
      if (!strcmp(r->name, v->globals[j].name)) {
        break;
      }
    }
    if (j == v->global_count) {
      return false;
    }
  }
  // Linked metadata must terminate; recursive type edges remain legal.
  for (size_t i = 0; i < c->node_count; i++) {
    GraphNode node = c->nodes[i];
    const void *p = node.ptr;
    if (node.kind == NODE_TYPE) {
      const Type *t = p;
      const Type *path[CODEC_MAX_DEPTH];
      if (!type_shape(c, t, path, 0)) {
        return false;
      }
      continue;
    }
    for (size_t depth = 0; p; depth++) {
      if (depth >= CODEC_MAX_DEPTH) {
        return false;
      }
      switch (node.kind) {
      case NODE_LIST:
        p = ((TypeList *)p)->next;
        break;
      case NODE_TRAIT:
        p = ((TypeClass *)p)->next;
        break;
      case NODE_PRED:
        p = ((Predicate *)p)->next;
        break;
      case NODE_ENV:
        p = ((TypeEnv *)p)->next;
        break;
      default:
        return false;
      }
    }
  }
  return true;
}

static MirModule *find_scope(Codec *c, MirModuleId root, const char *name) {
  MirProgram *p = &c->decoded->program;
  if (root >= p->modules.len) {
    return NULL;
  }
  if (!name) {
    return p->modules.items[root];
  }
  for (size_t i = 0; i < p->modules.len; i++) {
    MirModule *m = p->modules.items[i];
    if (!m->name || strcmp(m->name, name)) {
      continue;
    }
    MirModuleId parent = m->parent;
    for (size_t depth = 0; parent < p->modules.len && depth < CODEC_MAX_DEPTH;
         depth++) {
      if (parent == root) {
        return m;
      }
      parent = p->modules.items[parent]->parent;
    }
  }
  return NULL;
}

static MirModule *new_scope(Codec *c, const char *name) {
  MirDecoded *d = c->decoded;
  MirProgram *p = &d->program;
  MirModule *m = codec_alloc(c, 1, sizeof(*m));
  Type *type = codec_alloc(c, 1, sizeof(*type));
  if (!m || !type) {
    return NULL;
  }
  *m = (MirModule){.id = p->modules.len,
                   .name = name ? name : d->view.identity,
                   .path = name ? NULL : d->view.identity,
                   .init = d->function_base + d->view.initializer,
                   .parent = name ? d->module_id : MIR_NO_MODULE,
                   .type = type};
  *type = (Type){.kind = T_MODULE};
  ht_init_with_allocator(
      &m->exports, (ht_allocator){.alloc = arena_ht_alloc, .ctx = d->arena});
  p->modules.items[p->modules.len++] = m;
  return m;
}

static void publish_module(Codec *c) {
  MirDecoded *d = c->decoded;
  MirProgram *p = &d->program;
  size_t capacity = d->module_id + 1 + d->view.export_count;
  MirModule **modules = codec_alloc(c, capacity, sizeof(*modules));
  if (!modules) {
    return;
  }
  if (d->module_id) {
    memcpy(modules, p->modules.items, d->module_id * sizeof(*modules));
  }
  p->modules =
      (MirModuleVec){.items = modules, .len = d->module_id, .cap = capacity};
  MirModule *root = new_scope(c, NULL);
  if (!root) {
    return;
  }
  p->root_module = MIR_NO_MODULE;
  p->build_module = MIR_NO_MODULE;

  // Allocate namespace shells before resolving aliases and nested exports.
  for (size_t i = 0; i < d->view.export_count && c->status == MIR_UNIT_OK;
       i++) {
    const MirUnitExport *e = &d->view.exports[i];
    if (e->target.kind == MIR_UNIT_MODULE && e->target.name &&
        !strcmp(e->target.module, d->view.identity) &&
        !find_scope(c, d->module_id, e->target.name)) {
      new_scope(c, e->target.name);
    }
  }
  // Restore lexical parents before publishing symbols in nested namespaces.
  for (size_t i = d->module_id + 1; i < p->modules.len; i++) {
    MirModule *m = p->modules.items[i];
    const char *slash = strrchr(m->name, '/');
    if (!slash) {
      continue;
    }
    char *parent_name = codec_alloc(c, slash - m->name + 1, 1);
    if (!parent_name) {
      return;
    }
    memcpy(parent_name, m->name, slash - m->name);
    MirModule *parent = find_scope(c, d->module_id, parent_name);
    if (!parent || parent == m) {
      c->status = MIR_UNIT_INVALID;
      return;
    }
    m->parent = parent->id;
  }
  for (size_t i = 0; i < d->view.export_count && c->status == MIR_UNIT_OK;
       i++) {
    const MirUnitExport *e = &d->view.exports[i];
    MirModule *m = find_scope(c, d->module_id, e->scope);
    MirSymbol *s = codec_alloc(c, 1, sizeof(*s));
    TypeEnv *env = codec_alloc(c, 1, sizeof(*env));
    if (!m || !s || !env) {
      c->status = MIR_UNIT_INVALID;
      return;
    }
    *env = *e->scheme;
    env->next = m->type->data.T_MODULE.env;
    m->type->data.T_MODULE.env = env;
    m->type->data.T_MODULE.size++;
    s->type = (Type *)e->type;
    s->owner_module = m->id;
    s->global_slot = -1;
    s->global_value = MIR_NO_VALUE;
    switch (e->target.kind) {
    case MIR_UNIT_FUNCTION:
    case MIR_UNIT_EXTERN:
      s->kind = e->target.kind == MIR_UNIT_FUNCTION
                    ? MIR_SYMBOL_FUNCTION
                    : MIR_SYMBOL_EXTERN_FUNCTION;
      s->as.function = resolve_fn(c, e->target, s->type);
      break;
    case MIR_UNIT_GLOBAL:
      s->kind = MIR_SYMBOL_GLOBAL;
      s->as.global_name =
          mir_arena_printf(d->arena, "%s:%s", e->target.module, e->target.name);
      break;
    case MIR_UNIT_MODULE: {
      MirModuleId owner = resolve_module(c, e->target.module);
      MirModule *target = find_scope(c, owner, e->target.name);
      if (!target) {
        c->status = MIR_UNIT_INVALID;
        return;
      }
      s->kind = MIR_SYMBOL_MODULE;
      s->as.module = target->id;
      s->type = target->type;
      env->type = target->type;
      break;
    }
    case MIR_UNIT_EXTENSION: {
      const MirExtProvider *provider =
          mir_ext_find(e->extension.provider, e->extension.version);
      if (!provider || !provider->unpack(&e->extension, d->arena, s)) {
        c->status = MIR_UNIT_UNSUPPORTED;
        return;
      }
      break;
    }
    case MIR_UNIT_TYPE:
      s->kind = MIR_SYMBOL_TYPE;
      break;
    default:
      c->status = MIR_UNIT_UNSUPPORTED;
      return;
    }
    if (!ht_set(&m->exports, e->name, s)) {
      c->status = MIR_UNIT_NO_MEMORY;
    }
  }
  p->type_env = root->type->data.T_MODULE.env;
}

MirUnitStatus mir_codec_encode(const MirUnit *unit, unsigned char **bytes,
                               size_t *length) {
  if (!bytes || !length) {
    return MIR_UNIT_INVALID;
  }
  *bytes = NULL;
  *length = 0;
  if (!unit) {
    return MIR_UNIT_INVALID;
  }
  Codec c = {.mode = CODEC_WRITE, .unit = unit};
  scalar(&c, CODEC_MAGIC, 4);
  scalar(&c, CODEC_VERSION, 4);
  MirUnitView view = *mir_unit_view(unit);
  unit_fields(&c, &view);
  if (c.status == MIR_UNIT_OK && !validate(&c, &view)) {
    if (c.status == MIR_UNIT_OK) {
      c.status = MIR_UNIT_INVALID;
    }
  }
  free(c.nodes);
  free(c.vars);
  if (c.status != MIR_UNIT_OK) {
    free(c.bytes);
    return c.status;
  }
  *bytes = c.bytes;
  *length = c.offset;
  return MIR_UNIT_OK;
}

static MirUnitStatus decode(const unsigned char *bytes, size_t length,
                            const MirProgram *imports, DecodeMode mode,
                            MirDecoded **out) {
  if (!out) {
    return MIR_UNIT_INVALID;
  }
  *out = NULL;
  if (!bytes || length > CODEC_MAX_BYTES || length < 8 ||
      (imports && (imports->functions.len > CODEC_MAX_ITEMS ||
                   imports->modules.len >= CODEC_MAX_ITEMS))) {
    return MIR_UNIT_INVALID;
  }
  MirDecoded *d = calloc(1, sizeof(*d));
  if (!d) {
    return MIR_UNIT_NO_MEMORY;
  }
  d->mode = mode;
  d->arena = mir_arena_create();
  if (!d->arena) {
    free(d);
    return MIR_UNIT_NO_MEMORY;
  }
  d->program.arena = d->arena;
  if (imports) {
    d->program.functions = imports->functions;
    d->program.functions.cap = d->program.functions.len;
    d->program.modules = imports->modules;
    d->program.modules.cap = d->program.modules.len;
    d->program.generation = imports->generation;
  }
  d->function_base = d->program.functions.len;
  d->module_id = d->program.modules.len;
  ht_init_with_allocator(
      &d->program.builtins,
      (ht_allocator){.alloc = arena_ht_alloc, .ctx = d->arena});
  mir_register_core_builtins(&d->program);
  if (mode == DECODE_EXECUTION) {
    MirCtx ctx = {0};
    ylc_run_mir_program_init_hooks(&d->program, &ctx);
  }
  Codec c = {.mode = CODEC_READ,
             .decoded = d,
             .bytes = (unsigned char *)bytes,
             .length = length};
  unsigned magic = scalar(&c, 0, 4);
  unsigned version = scalar(&c, 0, 4);
  if (magic != CODEC_MAGIC) {
    c.status = MIR_UNIT_INVALID;
  }
  if (version != CODEC_VERSION) {
    c.status = MIR_UNIT_UNSUPPORTED;
  }
  if (c.status == MIR_UNIT_OK) {
    unit_fields(&c, &d->view);
  }
  if (c.status == MIR_UNIT_OK &&
      (c.offset != length || !validate(&c, &d->view))) {
    if (c.status == MIR_UNIT_OK) {
      c.status = MIR_UNIT_INVALID;
    }
  }
  // Inspection returns the artifact's symbolic view without binding exports.
  if (c.status == MIR_UNIT_OK && mode == DECODE_EXECUTION) {
    publish_module(&c);
  }
  free(c.nodes);
  free(c.vars);
  if (c.status != MIR_UNIT_OK) {
    mir_codec_free(d);
    return c.status;
  }
  *out = d;
  return MIR_UNIT_OK;
}

MirUnitStatus mir_codec_decode_into(const unsigned char *bytes, size_t length,
                                    const MirProgram *imports,
                                    MirDecoded **out) {
  return decode(bytes, length, imports, DECODE_EXECUTION, out);
}

MirUnitStatus mir_codec_decode(const unsigned char *bytes, size_t length,
                               MirDecoded **out) {
  return decode(bytes, length, NULL, DECODE_EXECUTION, out);
}

MirUnitStatus mir_codec_inspect(const unsigned char *bytes, size_t length,
                                MirDecoded **out) {
  return decode(bytes, length, NULL, DECODE_INSPECTION, out);
}

void mir_codec_free(MirDecoded *d) {
  if (!d) {
    return;
  }
  mir_arena_destroy(d->arena);
  free(d->globals);
  free(d);
}

const MirUnitView *mir_codec_view(const MirDecoded *d) {
  return d ? &d->view : NULL;
}

MirProgram *mir_codec_program(MirDecoded *d) {
  return d && d->mode == DECODE_EXECUTION ? &d->program : NULL;
}

MirUnitStatus mir_codec_global_ref(const MirDecoded *d, const MirOp *op,
                                   MirUnitRef *out) {
  if (!d || !op || !out || !op->global_name) {
    return MIR_UNIT_INVALID;
  }
  *out = (MirUnitRef){0};
  for (size_t i = 0; i < d->global_count; i++) {
    const GlobalRef *g = &d->globals[i];
    if (!strcmp(op->global_name, g->name)) {
      *out = g->ref;
      return MIR_UNIT_OK;
    }
  }
  return MIR_UNIT_INVALID;
}
