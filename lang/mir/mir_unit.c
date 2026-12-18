#include "mir_unit.h"
#include "input.h"

#include <stdlib.h>
#include <string.h>

struct MirUnit {
  MirUnitView view;
  MirArena *arena;
  const MirProgram *program;
  const MirModule *module;
  const char **identities;
  const char **scopes;
  MirModuleId *owners;
  MirUnitRef *dependencies;
};

typedef struct {
  const void **seen;
  size_t len;
  size_t capacity;
  MirUnitStatus status;
} TypeCheck;

enum { CHECK_INITIAL_CAPACITY = 64, CHECK_MAX_DEPTH = 1024, CHECK_MAX_ITEMS = 100000 };

// The codec will traverse these graphs; reject opaque state before accepting them.
static bool check_seen(TypeCheck *check, const void *value) {
  if (!value || check->status != MIR_UNIT_OK) {
    return true;
  }
  for (size_t i = 0; i < check->len; i++) {
    if (check->seen[i] == value) {
      return true;
    }
  }
  if (check->len == check->capacity) {
    size_t capacity = check->capacity ? check->capacity * 2 : CHECK_INITIAL_CAPACITY;
    const void **seen = realloc(check->seen, capacity * sizeof(*seen));
    if (!seen) {
      check->status = MIR_UNIT_NO_MEMORY;
      return true;
    }
    check->seen = seen;
    check->capacity = capacity;
  }
  check->seen[check->len++] = value;
  return false;
}

static void check_type(TypeCheck *check, const Type *type, unsigned depth);
static void check_env(TypeCheck *check, const TypeEnv *env, unsigned depth);

static void check_types(TypeCheck *check, const TypeList *list, unsigned depth) {
  for (; list && !check_seen(check, list); list = list->next) {
    check_type(check, list->type, depth + 1);
  }
}

static void check_trait(TypeCheck *check, const TypeClass *trait, unsigned depth) {
  for (; trait && !check_seen(check, trait); trait = trait->next) {
    check_type(check, trait->module, depth + 1);
    check_types(check, trait->params, depth + 1);
  }
}

static void check_env(TypeCheck *check, const TypeEnv *env, unsigned depth) {
  for (; env && !check_seen(check, env); env = env->next) {
    check_type(check, env->type, depth + 1);
    check_types(check, env->scheme_vars, depth + 1);
    for (const Predicate *p = env->predicates; p && !check_seen(check, p); p = p->next) {
      check_trait(check, p->trait, depth + 1);
      switch (p->kind) {
      case PRED_TRAIT:
        check_type(check, p->data.TRAIT.type, depth + 1);
        check_types(check, p->data.TRAIT.params, depth + 1);
        break;
      case PRED_COMPARABLE:
        check_type(check, p->data.COMPARABLE.witness, depth + 1);
        if (!p->data.COMPARABLE.args) {
          check->status = MIR_UNIT_INVALID;
          break;
        }
        for (size_t i = 0; p->data.COMPARABLE.args[i]; i++) {
          check_type(check, p->data.COMPARABLE.args[i], depth + 1);
        }
        break;
      case PRED_HAS_FIELD:
        check_type(check, p->data.HAS_FIELD.record, depth + 1);
        check_type(check, p->data.HAS_FIELD.field_type, depth + 1);
        break;
      default:
        check->status = MIR_UNIT_UNSUPPORTED;
      }
    }
  }
}

static void check_type(TypeCheck *check, const Type *type, unsigned depth) {
  if (depth > CHECK_MAX_DEPTH) {
    check->status = MIR_UNIT_UNSUPPORTED;
    return;
  }
  if (check_seen(check, type)) {
    return;
  }
  if (type->constructor && !type_core_constructor(type)) {
    check->status = MIR_UNIT_UNSUPPORTED;
    return;
  }
  if (type->meta && type->kind != T_VAR && type->kind != T_MODULE) {
    check->status = MIR_UNIT_UNSUPPORTED;
    return;
  }
  check_type(check, type->closure_meta, depth + 1);
  check_trait(check, type->implements, depth + 1);
  switch (type->kind) {
  case T_FN:
    check_type(check, type->data.T_FN.from, depth + 1);
    check_type(check, type->data.T_FN.to, depth + 1);
    break;
  case T_CONS:
  case T_SUM:
    if (type->data.T_CONS.num_args < 0 ||
        (type->data.T_CONS.num_args && !type->data.T_CONS.args)) {
      check->status = MIR_UNIT_INVALID;
      break;
    }
    for (int i = 0; i < type->data.T_CONS.num_args; i++) {
      check_type(check, type->data.T_CONS.args[i], depth + 1);
    }
    break;
  case T_VAR:
    check_type(check, type->meta, depth + 1);
    break;
  case T_MODULE: {
    check_env(check, type->data.T_MODULE.env, depth + 1);
    const ModuleTypeMeta *meta = type->meta;
    if (meta && (meta->num_type_params < 0 || meta->num_value_params < 0 ||
                 (meta->num_type_params && !meta->type_params))) {
      check->status = MIR_UNIT_INVALID;
      break;
    }
    for (int i = 0; meta && i < meta->num_type_params; i++) {
      check_type(check, meta->type_params[i], depth + 1);
    }
    break;
  }
  case T_RECURSIVE_REF:
    check_env(check, type->data.T_RECURSIVE_REF.decl, depth + 1);
    break;
  case T_INT:
  case T_UINT64:
  case T_NUM:
  case T_CHAR:
  case T_BOOL:
  case T_VOID:
  case T_STRING:
  case T_EMPTY_LIST:
    break;
  default:
    check->status = MIR_UNIT_UNSUPPORTED;
  }
}

static const char *module_identity(const MirUnit *unit, MirModuleId id) {
  if (id >= unit->program->modules.len) {
    return NULL;
  }
  return unit->identities[id];
}

MirUnitStatus mir_unit_fn_ref(const MirUnit *unit, const MirFunction *fn,
                              MirUnitRef *out) {
  if (!unit || !fn || !out) {
    return MIR_UNIT_INVALID;
  }
  *out = (MirUnitRef){0};
  if (fn->is_extern) {
    if (!fn->name) {
      return MIR_UNIT_INVALID;
    }
    *out = (MirUnitRef){.kind = MIR_UNIT_EXTERN, .name = fn->name};
    return MIR_UNIT_OK;
  }
  if (fn->id >= unit->program->imported_functions &&
      fn->owner_generation != unit->program->generation) {
    return MIR_UNIT_UNSUPPORTED;
  }
  const char *identity = module_identity(unit, fn->materialization_module);
  if (!identity) {
    return MIR_UNIT_UNSUPPORTED;
  }
  unsigned index = 0;
  for (size_t i = 0; i < unit->program->functions.len; i++) {
    const MirFunction *candidate = unit->program->functions.items[i];
    if (candidate == fn) {
      *out = (MirUnitRef){.kind = MIR_UNIT_FUNCTION, .module = identity,
                         .index = index};
      return MIR_UNIT_OK;
    }
    if (candidate && !candidate->is_extern &&
        (i < unit->program->imported_functions ||
         candidate->owner_generation == unit->program->generation) &&
        candidate->materialization_module < unit->program->modules.len &&
        unit->owners[candidate->materialization_module] ==
            unit->owners[fn->materialization_module]) {
      index++;
    }
  }
  return MIR_UNIT_INVALID;
}

static MirUnitStatus global_ref(const MirUnit *unit, const MirSymbol *symbol,
                                 MirUnitRef *out) {
  for (size_t i = 0; i < unit->program->modules.len; i++) {
    const MirModule *module = unit->program->modules.items[i];
    hti it = ht_iterator((ht *)&module->exports);
    while (ht_next(&it)) {
      const MirSymbol *candidate = it.value;
      // Open-import stubs are aliases, not owners of the stored value.
      if (!candidate || candidate->kind != MIR_SYMBOL_GLOBAL ||
          candidate->module_member_name || !candidate->as.global_name ||
          !symbol->as.global_name ||
          strcmp(candidate->as.global_name, symbol->as.global_name) ||
          candidate->global_slot != symbol->global_slot) {
        continue;
      }
      const char *identity = module_identity(unit, candidate->owner_module);
      if (!identity) {
        return MIR_UNIT_UNSUPPORTED;
      }
      *out = (MirUnitRef){.kind = MIR_UNIT_GLOBAL, .module = identity,
                         .name = unit->scopes[candidate->owner_module]
                             ? mir_arena_printf(unit->arena, "%s/%s",
                                 unit->scopes[candidate->owner_module], it.key)
                             : it.key};
      return MIR_UNIT_OK;
    }
  }
  return MIR_UNIT_UNSUPPORTED;
}

MirUnitStatus mir_unit_global_ref(const MirUnit *unit, const MirOp *op,
                                  MirUnitRef *out) {
  if (!unit || !op || !out ||
      (op->kind != MIR_OP_KIND_GLOBAL_LOAD && op->kind != MIR_OP_KIND_GLOBAL_STORE)) {
    return MIR_UNIT_INVALID;
  }
  *out = (MirUnitRef){0};
  MirSymbol symbol = {.kind = MIR_SYMBOL_GLOBAL, .global_slot = op->global_slot,
                      .as.global_name = op->global_name};
  return global_ref(unit, &symbol, out);
}

static bool same_text(const char *a, const char *b) {
  return a == b || (a && b && !strcmp(a, b));
}

static MirUnitStatus add_dependency(MirUnit *unit, MirUnitRef ref) {
  if (ref.kind == MIR_UNIT_NONE ||
      (ref.module && !strcmp(ref.module, unit->view.identity))) {
    return MIR_UNIT_OK;
  }
  for (size_t i = 0; i < unit->view.dependency_count; i++) {
    MirUnitRef old = unit->dependencies[i];
    if (old.kind == ref.kind && old.index == ref.index &&
        same_text(old.module, ref.module) && same_text(old.name, ref.name)) {
      return MIR_UNIT_OK;
    }
  }
  size_t count = unit->view.dependency_count + 1;
  MirUnitRef *refs = realloc(unit->dependencies, count * sizeof(*refs));
  if (!refs) {
    return MIR_UNIT_NO_MEMORY;
  }
  refs[count - 1] = ref;
  unit->dependencies = refs;
  unit->view.dependencies = refs;
  unit->view.dependency_count = count;
  return MIR_UNIT_OK;
}

static MirUnitStatus add_function_ref(MirUnit *unit, const MirFunction *fn) {
  MirUnitRef ref;
  MirUnitStatus status = mir_unit_fn_ref(unit, fn, &ref);
  return status == MIR_UNIT_OK ? add_dependency(unit, ref) : status;
}

static MirUnitStatus check_function(MirUnit *unit, const MirFunction *fn,
                                     TypeCheck *check) {
  check_type(check, fn->type, 0);
  check_type(check, fn->specialization_type, 0);
  for (size_t i = 0; i < fn->params.len; i++) {
    check_type(check, fn->params.items[i].type, 0);
  }
  for (size_t i = 0; i < fn->values.len; i++) {
    check_type(check, fn->values.items[i].type, 0);
  }
  for (size_t bi = 0; bi < fn->blocks.len; bi++) {
    const MirBlock *block = fn->blocks.items[bi];
    for (size_t ii = 0; ii < block->instrs.len; ii++) {
      const MirInstr *instr = &block->instrs.items[ii];
      check_type(check, instr->type, 0);
      MirUnitStatus status = MIR_UNIT_OK;
      switch (instr->kind) {
      case MIR_FN_REF:
        status = add_function_ref(unit, instr->data.fn_ref.fn);
        break;
      case MIR_OP:
        check_type(check, instr->data.op.from_type, 0);
        check_type(check, instr->data.op.to_type, 0);
        if (instr->data.op.kind == MIR_OP_KIND_SIZEOF ||
            instr->data.op.kind == MIR_OP_KIND_DLOPEN) {
          // These still depend on source AST or compile-time loader effects.
          return MIR_UNIT_UNSUPPORTED;
        }
        if (instr->data.op.kind == MIR_OP_KIND_GLOBAL_LOAD ||
            instr->data.op.kind == MIR_OP_KIND_GLOBAL_STORE) {
          MirUnitRef ref;
          status = mir_unit_global_ref(unit, &instr->data.op, &ref);
          if (status == MIR_UNIT_OK) {
            status = add_dependency(unit, ref);
          }
        }
        break;
      case MIR_EXTRACT:
        check_type(check, instr->data.extract.constructor_type, 0);
        break;
      case MIR_CONSTRUCT:
        check_type(check, instr->data.construct.constructor_type, 0);
        if (instr->data.construct.kind == MIR_CONSTRUCT_CLOSURE &&
            instr->data.construct.impl_fn != MIR_NO_FUNCTION) {
          unsigned id = instr->data.construct.impl_fn;
          if (id >= unit->program->functions.len) {
            return MIR_UNIT_INVALID;
          }
          status = add_function_ref(unit, unit->program->functions.items[id]);
        }
        break;
      case MIR_CALL:
      case MIR_CORO_NEW:
      case MIR_CORO_NEXT:
      case MIR_CORO_RESET: {
        check_type(check, instr->data.call.callee_type, 0);
        const MirBuiltinSymbol *builtin = instr->data.call.builtin;
        if (builtin) {
          if ((builtin->kind != MIR_BUILTIN_SYMBOL_CORE &&
               !mir_ext_builtin(builtin)) || builtin->data ||
              !builtin->name || !instr->data.call.builtin_name ||
              strcmp(builtin->name, instr->data.call.builtin_name)) {
            return MIR_UNIT_UNSUPPORTED;
          }
          status = add_dependency(unit, (MirUnitRef){.kind = MIR_UNIT_BUILTIN,
                                                     .name = builtin->name});
        } else if (instr->data.call.builtin_name) {
          return MIR_UNIT_UNSUPPORTED;
        }
        if (status == MIR_UNIT_OK && instr->data.call.specialized_fn) {
          status = add_function_ref(unit, instr->data.call.specialized_fn);
        }
        break;
      }
      case MIR_CONST:
      case MIR_PHI:
        break;
      default:
        return MIR_UNIT_UNSUPPORTED;
      }
      if (status != MIR_UNIT_OK) {
        return status;
      }
    }
  }
  return check->status;
}

static const TypeEnv *export_scheme(const MirModule *module, const char *name) {
  const Type *type = module->type;
  while (type && type->kind == T_FN) {
    type = type->data.T_FN.to;
  }
  if (!type || type->kind != T_MODULE) {
    return NULL;
  }
  for (const TypeEnv *e = type->data.T_MODULE.env; e; e = e->next) {
    if (e->name && !strcmp(e->name, name)) {
      return e;
    }
  }
  return NULL;
}

static int compare_exports(const void *left, const void *right) {
  const MirUnitExport *a = left, *b = right;
  int scope = strcmp(a->scope ? a->scope : "", b->scope ? b->scope : "");
  return scope ? scope : strcmp(a->name, b->name);
}

static MirUnitStatus build_exports(MirUnit *unit, TypeCheck *check) {
  size_t count = 0;
  for (size_t i = 0; i < unit->program->modules.len; i++) {
    if (unit->owners[i] == unit->module->id) {
      count += ht_length((ht *)&unit->program->modules.items[i]->exports);
    }
  }
  MirUnitExport *exports = mir_arena_alloc(unit->arena, count * sizeof(*exports),
                                          __alignof__(MirUnitExport));
  MirUnitGlobal *globals = mir_arena_alloc(unit->arena, count * sizeof(*globals),
                                          __alignof__(MirUnitGlobal));
  if (!exports || !globals) {
    return MIR_UNIT_NO_MEMORY;
  }
  unit->view.exports = exports;
  unit->view.globals = globals;
  for (size_t mi = 0; mi < unit->program->modules.len; mi++) {
    if (unit->owners[mi] != unit->module->id) {
      continue;
    }
    const MirModule *module = unit->program->modules.items[mi];
    hti it = ht_iterator((ht *)&module->exports);
    while (ht_next(&it)) {
      const MirSymbol *symbol = it.value;
      if (!symbol) {
        return MIR_UNIT_INVALID;
      }
      MirUnitRef ref = {0};
      MirExtPayload extension = {0};
      MirUnitStatus status = MIR_UNIT_OK;
      switch (symbol->kind) {
      case MIR_SYMBOL_FUNCTION:
      case MIR_SYMBOL_EXTERN_FUNCTION:
        status = mir_unit_fn_ref(unit, symbol->as.function, &ref);
        break;
      case MIR_SYMBOL_GLOBAL:
        status = global_ref(unit, symbol, &ref);
        break;
      case MIR_SYMBOL_CUSTOM:
        if (!mir_ext_pack(symbol, unit->arena, &extension)) {
          return MIR_UNIT_UNSUPPORTED;
        }
        ref.kind = MIR_UNIT_EXTENSION;
        for (size_t i = 0; i < extension.function_count; i++) {
          status = add_function_ref(unit, extension.functions[i]);
          if (status != MIR_UNIT_OK) {
            return status;
          }
        }
        break;
      case MIR_SYMBOL_TYPE:
        ref.kind = MIR_UNIT_TYPE;
        break;
      case MIR_SYMBOL_MODULE:
        ref.kind = MIR_UNIT_MODULE;
        ref.module = module_identity(unit, symbol->as.module);
        ref.name = unit->scopes[symbol->as.module];
        if (!ref.module) {
          return MIR_UNIT_UNSUPPORTED;
        }
        break;
      default:
        return MIR_UNIT_UNSUPPORTED;
      }
      if (status != MIR_UNIT_OK) {
        return status;
      }
      const TypeEnv *scheme = export_scheme(module, it.key);
      if (!scheme) {
        return MIR_UNIT_UNSUPPORTED;
      }
      check_type(check, symbol->type, 0);
      check_env(check, scheme, 0);
      exports[unit->view.export_count++] =
          (MirUnitExport){.name = it.key, .scope = unit->scopes[mi], .target = ref,
                          .type = symbol->type, .scheme = scheme, .extension = extension};
      status = add_dependency(unit, ref);
      if (status != MIR_UNIT_OK) {
        return status;
      }
    }
  }
  qsort(exports, unit->view.export_count, sizeof(*exports), compare_exports);
  for (size_t i = 0; i < unit->view.export_count; i++) {
    const MirUnitExport *e = &exports[i];
    if (e->target.kind != MIR_UNIT_GLOBAL ||
        !same_text(e->target.module, unit->view.identity)) {
      continue;
    }
    bool exists = false;
    for (size_t j = 0; j < unit->view.global_count; j++) {
      exists |= !strcmp(globals[j].name, e->target.name);
    }
    if (!exists) {
      globals[unit->view.global_count++] =
          (MirUnitGlobal){.name = e->target.name, .type = e->type};
    }
  }
  return check->status;
}

MirUnitStatus mir_unit_build(const MirProgram *program, MirModuleId module,
                             const char *root_identity, MirUnit **out) {
  if (!out) {
    return MIR_UNIT_INVALID;
  }
  *out = NULL;
  if (!program || program->had_error || !program->modules.items ||
      !program->functions.items || module >= program->modules.len ||
      !program->modules.items[module] ||
      !root_identity || !*root_identity) {
    return MIR_UNIT_INVALID;
  }
  MirUnit *unit = calloc(1, sizeof(*unit));
  if (!unit) {
    return MIR_UNIT_NO_MEMORY;
  }
  unit->arena = mir_arena_create();
  unit->program = program;
  unit->module = program->modules.items[module];
  if (!unit->arena) {
    mir_unit_free(unit);
    return MIR_UNIT_NO_MEMORY;
  }
  unit->identities = mir_arena_alloc(unit->arena,
      program->modules.len * sizeof(*unit->identities), __alignof__(const char *));
  unit->scopes = mir_arena_alloc(unit->arena,
      program->modules.len * sizeof(*unit->scopes), __alignof__(const char *));
  unit->owners = mir_arena_alloc(unit->arena,
      program->modules.len * sizeof(*unit->owners), __alignof__(MirModuleId));
  if (!unit->identities || !unit->scopes || !unit->owners) {
    mir_unit_free(unit);
    return MIR_UNIT_NO_MEMORY;
  }
  // Fallback import paths may contain './'; use the same lexical identity.
  for (size_t i = 0; i < program->modules.len; i++) {
    const MirModule *candidate = program->modules.items[i];
    const char *path = i == program->root_module ? root_identity
                                                : candidate ? candidate->path : NULL;
    unit->identities[i] = NULL;
    unit->scopes[i] = NULL;
    unit->owners[i] = i;
    if (!path) {
      if (!candidate || candidate->parent >= i || !unit->identities[candidate->parent]) {
        continue;
      }
      MirModuleId parent = candidate->parent;
      const char *name = NULL;
      hti it = ht_iterator(&program->modules.items[parent]->exports);
      while (ht_next(&it)) {
        MirSymbol *symbol = it.value;
        if (symbol->kind == MIR_SYMBOL_MODULE && symbol->as.module == i &&
            (!name || strcmp(it.key, name) < 0)) {
          name = it.key;
        }
      }
      if (!name) {
        continue;
      }
      unit->owners[i] = unit->owners[parent];
      unit->identities[i] = unit->identities[parent];
      unit->scopes[i] = unit->scopes[parent]
          ? mir_arena_printf(unit->arena, "%s/%s", unit->scopes[parent], name)
          : mir_arena_strdup(unit->arena, name);
      continue;
    }
    char *normalized = normalize_path(path);
    if (!normalized) {
      mir_unit_free(unit);
      return MIR_UNIT_NO_MEMORY;
    }
    unit->identities[i] = mir_arena_strdup(unit->arena, normalized);
    free(normalized);
    if (!unit->identities[i]) {
      mir_unit_free(unit);
      return MIR_UNIT_NO_MEMORY;
    }
  }
  unit->view.identity = module_identity(unit, module);
  if (!unit->view.identity || unit->module->init >= program->functions.len) {
    mir_unit_free(unit);
    return MIR_UNIT_UNSUPPORTED;
  }
  MirUnitFunction *functions = mir_arena_alloc(
      unit->arena, program->functions.len * sizeof(*functions),
      __alignof__(MirUnitFunction));
  if (!functions) {
    mir_unit_free(unit);
    return MIR_UNIT_NO_MEMORY;
  }
  unit->view.functions = functions;
  TypeCheck check = {0};
  MirUnitStatus status = build_exports(unit, &check);
  MirUnitRef initializer;
  if (status == MIR_UNIT_OK) {
    status = mir_unit_fn_ref(unit, program->functions.items[unit->module->init],
                             &initializer);
    if (status == MIR_UNIT_OK && !same_text(initializer.module, unit->view.identity)) {
      status = MIR_UNIT_UNSUPPORTED;
    }
  }
  if (status == MIR_UNIT_OK) {
    unit->view.initializer = initializer.index;
  }
  for (size_t i = 0; status == MIR_UNIT_OK && i < program->functions.len; i++) {
    const MirFunction *fn = program->functions.items[i];
    if (!fn || fn->is_extern || fn->materialization_module >= program->modules.len ||
        unit->owners[fn->materialization_module] != module) {
      continue;
    }
    if (fn->owner_generation != program->generation) {
      status = MIR_UNIT_UNSUPPORTED;
      break;
    }
    MirUnitFunction *entry = &functions[unit->view.function_count];
    *entry = (MirUnitFunction){.id = unit->view.function_count, .source = fn};
    const MirFunction *definition = fn;
    while (definition->specialization_of) {
      definition = definition->specialization_of;
    }
    status = mir_unit_fn_ref(unit, definition, &entry->definition);
    if (status == MIR_UNIT_OK && fn->specialization_of) {
      status = mir_unit_fn_ref(unit, fn->specialization_of, &entry->template_ref);
      if (status == MIR_UNIT_OK) {
        status = add_dependency(unit, entry->template_ref);
      }
    }
    if (status == MIR_UNIT_OK) {
      status = check_function(unit, fn, &check);
    }
    unit->view.function_count++;
  }
  free(check.seen);
  if (status != MIR_UNIT_OK) {
    mir_unit_free(unit);
    return status;
  }
  *out = unit;
  return MIR_UNIT_OK;
}

const MirUnitView *mir_unit_view(const MirUnit *unit) {
  return unit ? &unit->view : NULL;
}

const MirFunction *mir_unit_function(const MirUnit *unit, MirFunctionId id) {
  return unit && id < unit->program->functions.len
             ? unit->program->functions.items[id] : NULL;
}

void mir_unit_free(MirUnit *unit) {
  if (!unit) {
    return;
  }
  mir_arena_destroy(unit->arena);
  free(unit->dependencies);
  free(unit);
}

MirUnitStatus mir_unit_set_operators(MirUnit *unit, const char *const *names,
                                    size_t count) {
  if (!unit || count > CHECK_MAX_ITEMS || (count && !names)) {
    return MIR_UNIT_INVALID;
  }
  const char **copy = mir_arena_alloc(unit->arena, (count ? count : 1) * sizeof(*copy),
                                     __alignof__(const char *));
  if (!copy) {
    return MIR_UNIT_NO_MEMORY;
  }
  for (size_t i = 0; i < count; i++) {
    if (!names[i] || !*names[i]) {
      return MIR_UNIT_INVALID;
    }
    copy[i] = names[i];
  }
  unit->view.operators = copy;
  unit->view.operator_count = count;
  return MIR_UNIT_OK;
}
