#include "mir/mir_unit.h"
#include "config.h"
#include "modules.h"
#include "types/builtins.h"
#include "types/inference.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

typedef struct {
  MirArena *arena;
  MirArena *durable;
  MirProgram *program;
  ht table;
  MirStackFrame frame;
} Fixture;

static Fixture build(const char *source) {
  init_module_registry();
  Ast *ast = parse_input_buffer("unit_test.ylc", source);
  assert(ast);
  TICtx types = {.err_stream = stderr};
  assert(infer(ast, &types));

  Fixture f = {.arena = mir_arena_create(), .durable = mir_arena_create()};
  mir_stack_frame_init(NULL, &f.table, &f.frame, NULL);
  f.frame.durable_arena = f.durable;
  MirCtx ctx = {.env = types.env, .frame = &f.frame,
                .current_module = MIR_NO_MODULE};
  f.program = mir_build_program(f.arena, ast, &ctx);
  assert(f.program && !mir_program_had_error(f.program));
  return f;
}

static MirModule *find_module(Fixture *f, const char *suffix) {
  for (size_t i = 0; i < f->program->modules.len; i++) {
    MirModule *module = f->program->modules.items[i];
    if (module->path && strstr(module->path, suffix)) {
      return module;
    }
  }
  assert(!"missing module");
  return NULL;
}

static const MirUnitExport *find_export(const MirUnitView *view,
                                       const char *name) {
  for (size_t i = 0; i < view->export_count; i++) {
    if (!strcmp(view->exports[i].name, name)) {
      return &view->exports[i];
    }
  }
  assert(!"missing export");
  return NULL;
}

static void check_math(MirUnit *unit) {
  const MirUnitView *view = mir_unit_view(unit);
  assert(view && view->initializer < view->function_count);
  const MirUnitExport *clamp = find_export(view, "clamp");
  assert(clamp->target.kind == MIR_UNIT_FUNCTION);
  assert(clamp->scheme && clamp->scheme->scheme_vars);
  assert(clamp->target.index < view->function_count);
  assert(!view->functions[clamp->target.index].source->specialization_of);
  assert(find_export(view, "sqrt")->target.kind == MIR_UNIT_EXTERN);
  assert(find_export(view, "PI")->target.kind == MIR_UNIT_GLOBAL);
  assert(find_export(view, "rrand")->target.kind == MIR_UNIT_GLOBAL);
  assert(view->global_count == 4);

  // Global references must use symbols, never caller-assigned storage slots.
  const MirFunction *init = view->functions[view->initializer].source;
  size_t globals = 0;
  for (size_t bi = 0; bi < init->blocks.len; bi++) {
    MirBlock *block = init->blocks.items[bi];
    for (size_t ii = 0; ii < block->instrs.len; ii++) {
      MirInstr *instr = &block->instrs.items[ii];
      if (instr->kind != MIR_OP || instr->data.op.kind != MIR_OP_KIND_GLOBAL_STORE) {
        continue;
      }
      MirUnitRef ref;
      assert(mir_unit_global_ref(unit, &instr->data.op, &ref) == MIR_UNIT_OK);
      assert(ref.kind == MIR_UNIT_GLOBAL && !strcmp(ref.module, view->identity));
      assert(ref.name && !strchr(ref.name, '.'));
      globals++;
    }
  }
  assert(globals == view->global_count);
}

static void test_callers(void) {
  Fixture a = build("let prefix = 1; import std/Math; Math.clamp 0 10 12");
  MirModule *am = find_module(&a, "std/Math.ylc");
  MirUnit *au = NULL;
  assert(mir_unit_build(a.program, am->id, "caller-a", &au) == MIR_UNIT_OK);
  check_math(au);
  const MirUnitView *av = mir_unit_view(au);

  Fixture b = build("let padding = 2; let prefix = 1; import std/Math; "
                     "Math.clamp 0. 1. 2.");
  MirModule *bm = find_module(&b, "std/Math.ylc");
  MirUnit *bu = NULL;
  assert(mir_unit_build(b.program, bm->id, "caller-b", &bu) == MIR_UNIT_OK);
  check_math(bu);
  const MirUnitView *bv = mir_unit_view(bu);
  assert(!strcmp(av->identity, bv->identity));
  assert(av->function_count == bv->function_count);
  assert(av->export_count == bv->export_count);
  assert(av->global_count == bv->global_count);
  const MirSymbol *api = ht_get(&am->exports, "PI");
  const MirSymbol *bpi = ht_get(&bm->exports, "PI");
  assert(api->global_slot != bpi->global_slot);
  for (size_t i = 0; i < av->export_count; i++) {
    const MirUnitExport *ae = &av->exports[i], *be = &bv->exports[i];
    assert(!strcmp(ae->name, be->name));
    assert(ae->target.kind == be->target.kind);
    assert(ae->target.index == be->target.index);
  }

  // Requested specializations belong to their caller, not Math's base unit.
  size_t requested = 0;
  for (size_t i = 0; i < a.program->functions.len; i++) {
    MirFunction *fn = a.program->functions.items[i];
    if (!fn->specialization_of || !strstr(fn->name, "clamp")) {
      continue;
    }
    MirUnitRef ref;
    assert(mir_unit_fn_ref(au, fn, &ref) == MIR_UNIT_OK);
    assert(!strcmp(ref.module, "caller-a"));
    for (size_t j = 0; j < av->function_count; j++) {
      assert(av->functions[j].source != fn);
    }
    requested++;
  }
  assert(requested);

  Fixture c = build("import test/fixtures/module_cache/Helpers; "
                     "Helpers.choose [|1|]");
  MirModule *cm = find_module(&c, "std/Math.ylc");
  MirModule *helper = find_module(&c, "module_cache/Helpers.ylc");
  MirUnit *cu = NULL;
  assert(mir_unit_build(c.program, cm->id, "caller-c", &cu) == MIR_UNIT_OK);
  const MirUnitView *cv = mir_unit_view(cu);
  assert(!strcmp(cv->identity, av->identity));
  assert(cv->function_count == av->function_count);
  requested = 0;
  for (size_t i = 0; i < c.program->functions.len; i++) {
    MirFunction *fn = c.program->functions.items[i];
    if (!fn->specialization_of || !strstr(fn->name, "clamp")) {
      continue;
    }
    MirUnitRef ref;
    assert(mir_unit_fn_ref(cu, fn, &ref) == MIR_UNIT_OK);
    assert(!strcmp(ref.module, helper->path));
    assert(fn->definition_module == cm->id);
    assert(fn->materialization_module == helper->id);
    requested++;
  }
  assert(requested);
  mir_unit_free(au);
  mir_unit_free(bu);
  mir_unit_free(cu);
  mir_arena_destroy(a.arena);
  mir_arena_destroy(a.durable);
  mir_arena_destroy(b.arena);
  mir_arena_destroy(b.durable);
  mir_arena_destroy(c.arena);
  mir_arena_destroy(c.durable);
}

static void check_rejected(Fixture *f, MirModule *module) {
  MirUnit *unit = (MirUnit *)f;
  assert(mir_unit_build(f->program, module->id, "caller", &unit) ==
         MIR_UNIT_UNSUPPORTED);
  assert(!unit);
}

static void test_rejections(void) {
  Fixture f = build("import std/Math; 0");
  MirModule *module = find_module(&f, "std/Math.ylc");
  MirSymbol *symbol = ht_get(&module->exports, "max");
  assert(symbol && symbol->kind == MIR_SYMBOL_FUNCTION);
  MirSymbolKind kind = symbol->kind;
  symbol->kind = MIR_SYMBOL_CUSTOM;
  check_rejected(&f, module);
  symbol->kind = MIR_SYMBOL_EXPR;
  check_rejected(&f, module);
  symbol->kind = MIR_SYMBOL_GENERIC_MODULE;
  check_rejected(&f, module);
  symbol->kind = kind;

  Type *type = symbol->type;
  void *constructor = type->constructor;
  type->constructor = &f;
  check_rejected(&f, module);
  type->constructor = constructor;

  // Old REPL generations must not be interpreted using a new module-ID table.
  MirFunction *init = f.program->functions.items[module->init];
  unsigned generation = init->owner_generation;
  init->owner_generation--;
  check_rejected(&f, module);
  init->owner_generation = generation;

  MirUnit *unit = NULL;
  assert(mir_unit_build(f.program, module->id, "caller", &unit) == MIR_UNIT_OK);
  const MirUnitView *view = mir_unit_view(unit);
  // Comparable predicates carry a terminated vector, not always a pair.
  const MirUnitExport *clamp = find_export(view, "clamp");
  Predicate *predicate = clamp->scheme->predicates;
  while (predicate && predicate->kind != PRED_COMPARABLE) {
    predicate = predicate->next;
  }
  assert(predicate);
  Type opaque = {.kind = T_INT, .constructor = &f};
  Type **args = predicate->data.COMPARABLE.args;
  Type *extended[] = {args[0], args[1], &opaque, NULL};
  predicate->data.COMPARABLE.args = extended;
  check_rejected(&f, module);
  predicate->data.COMPARABLE.args = args;

  size_t checked = 0;
  for (size_t fi = 0; fi < view->function_count; fi++) {
    const MirFunction *fn = view->functions[fi].source;
    for (size_t bi = 0; bi < fn->blocks.len; bi++) {
      MirBlock *block = fn->blocks.items[bi];
      for (size_t ii = 0; ii < block->instrs.len; ii++) {
        MirInstr *instr = &block->instrs.items[ii];
        if (instr->kind != MIR_CALL || !instr->data.call.builtin) {
          continue;
        }
        MirBuiltinSymbol *builtin = instr->data.call.builtin;
        MirBuiltinSymbolKind builtin_kind = builtin->kind;
        builtin->kind = MIR_BUILTIN_SYMBOL_EXTENSION;
        check_rejected(&f, module);
        builtin->kind = builtin_kind;
        checked++;
        break;
      }
      if (checked) {
        break;
      }
    }
    if (checked) {
      break;
    }
  }
  assert(checked);
  mir_unit_free(unit);
  mir_arena_destroy(f.arena);
  mir_arena_destroy(f.durable);
}

static void test_unowned_wrapper(void) {
  Fixture f = build("import std/Math; 0");
  MirModule *module = find_module(&f, "std/Math.ylc");
  MirFunction *wrapper =
      mir_program_add_function(f.program, "cache_wrapper", &t_void, NULL);
  assert(wrapper);
  wrapper->materialization_module = MIR_NO_MODULE;

  // Native wrappers outside a file must not enter its local function index.
  MirUnit *unit = NULL;
  assert(mir_unit_build(f.program, module->id, "caller", &unit) == MIR_UNIT_OK);
  mir_unit_free(unit);
  mir_arena_destroy(f.arena);
  mir_arena_destroy(f.durable);
}

int main(void) {
  initialize_builtin_types();
  ylc_config.base_libs_dir = ".";
  test_callers();
  test_rejections();
  test_unowned_wrapper();
  puts("ok MIR module units");
  return 0;
}
