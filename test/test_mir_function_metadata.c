#include "mir/mir.h"
#include "parse.h"
#include "types/builtins.h"
#include "types/inference.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static Ast *infer_source(char *source, TICtx *ctx) {
  Ast *ast = parse_input(source, NULL);
  assert(ast);
  assert(infer(ast, ctx));
  return ast;
}

static void test_adapter_tags(void) {
  char source[] =
      "let user = fn () -> yield 1;;\n"
      "let a = iter [1, 2];\n"
      "let b = iter [|1, 2|];\n"
      "let c = cor_loop (iter [|1, 2|]);\n"
      "let d = cor_map (fn x -> x + 1) (user ());\n"
      "let e = cor_map_opt (fn x -> Some x) (user ());\n"
      "let f = cor_loop (user ());\n"
      "let g = cor_repeat 2 (user ());\n"
      "let h = cor_zip (user ()) (user ());\n"
      "0\n";
  TICtx types = {.err_stream = stderr};
  Ast *ast = infer_source(source, &types);
  MirArena *arena = mir_arena_create();
  MirCtx ctx = {.env = types.env, .current_module = MIR_NO_MODULE};
  MirProgram *program = mir_build_program(arena, ast, &ctx);
  assert(program && !mir_program_had_error(program));

  const struct {
    MirCoroOp op;
    const char *prefix;
  } expected[] = {
      {MIR_CORO_OP_ITER_LIST, "$builtin.iter.list."},
      {MIR_CORO_OP_ITER_ARRAY, "$builtin.iter.array."},
      {MIR_CORO_OP_ITER_ARRAY_LOOP, "$builtin.iter.array_loop."},
      {MIR_CORO_OP_MAP, "$builtin.cor_map."},
      {MIR_CORO_OP_MAP_OPT, "$builtin.cor_map_opt."},
      {MIR_CORO_OP_LOOP, "$builtin.cor_loop."},
      {MIR_CORO_OP_REPEAT, "$builtin.cor_repeat."},
      {MIR_CORO_OP_ZIP, "$builtin.cor_zip."},
  };
  for (size_t i = 0; i < sizeof(expected) / sizeof(*expected); i++) {
    size_t matches = 0;
    for (size_t j = 0; j < program->functions.len; j++) {
      MirFunction *fn = program->functions.items[j];
      if (fn->metadata.coro_op != expected[i].op) {
        continue;
      }
      assert(strncmp(fn->name, expected[i].prefix,
                     strlen(expected[i].prefix)) == 0);
      matches++;
    }
    assert(matches == 1);
  }

  // User coroutines retain no adapter semantics, even though they suspend.
  bool found_user = false;
  for (size_t i = 0; i < program->functions.len; i++) {
    MirFunction *fn = program->functions.items[i];
    if (strcmp(fn->name, "user") == 0) {
      found_user = true;
      assert(fn->metadata.coro_op == MIR_CORO_OP_NONE);
      assert(!fn->metadata.skip_rc_markers);
    }
  }
  assert(found_user);

  // Discovery reports adapter inputs, not unrelated iterator constructions.
  FILE *candidates = tmpfile();
  assert(candidates);
  mir_coro_fusion(program, candidates);
  rewind(candidates);
  char line[1024];
  size_t edges = 0;
  size_t constructors = 0;
  size_t bodies = 0;
  bool saw_yield = false;
  bool saw_resume = false;
  while (fgets(line, sizeof(line), candidates)) {
    if (strstr(line, "# coro fusion candidate")) {
      assert(strstr(line, "eligibility unchecked"));
      edges++;
    }
    if (strstr(line, " = coro.new $")) {
      constructors++;
    }
    if (strncmp(line, "# fn ", strlen("# fn ")) == 0) {
      bodies++;
    }
    saw_yield |= strstr(line, "yield ") != NULL;
    saw_resume |= strstr(line, "coro.next ") != NULL;
  }
  // Map, map-opt, loop, repeat, and both zip inputs connect to user().
  assert(edges == 6);
  assert(constructors == edges * 2);
  assert(bodies == constructors);
  assert(saw_yield && saw_resume);
  fclose(candidates);
  mir_program_destroy(program);
  mir_arena_destroy(arena);
}

static void test_metadata_specialization(void) {
  char source[] = "let identity = fn x -> x;; 0";
  TICtx types = {.err_stream = stderr};
  Ast *ast = infer_source(source, &types);
  MirArena *arena = mir_arena_create();
  ht table;
  MirStackFrame frame;
  mir_stack_frame_init(arena, &table, &frame, NULL);
  MirCtx ctx = {.env = types.env, .frame = &frame,
                .current_module = MIR_NO_MODULE};
  MirProgram *program = mir_build_program(arena, ast, &ctx);
  assert(program && !mir_program_had_error(program));
  MirFunction *original = NULL;
  for (size_t i = 0; i < program->functions.len; i++) {
    if (strcmp(program->functions.items[i]->name, "identity") == 0) {
      original = program->functions.items[i];
    }
  }
  assert(original);
  MirSymbol symbol = {.kind = MIR_SYMBOL_FUNCTION, .type = original->type,
                      .as.function = original};
  assert(mir_ctx_bind_symbol(&ctx, "identity", &symbol));
  assert(original->metadata.coro_op == MIR_CORO_OP_NONE);

  // Seed both fields to exercise copying independently of wrapper generation.
  original->metadata = (MirFnMetadata){.coro_op = MIR_CORO_OP_MAP,
                                      .skip_rc_markers = true};
  char call[] = "identity 1";
  Ast *application = infer_source(call, &types);
  ctx.env = types.env;
  MirFunction *caller = mir_program_add_function(program, "caller", NULL, NULL);
  MirBuilder builder;
  mir_builder_init(&builder, program, caller);
  mir_builder_position_at_end(&builder,
                              mir_function_add_block(caller, "entry"));
  mir_expr(&builder, application, &ctx);
  assert(!mir_program_had_error(program));

  MirFunction *specialized = NULL;
  for (size_t i = 0; i < program->functions.len; i++) {
    if (program->functions.items[i]->specialization_of == original) {
      specialized = program->functions.items[i];
    }
  }
  assert(specialized);
  assert(specialized->metadata.coro_op == MIR_CORO_OP_MAP);
  assert(specialized->metadata.skip_rc_markers);

  // Dump metadata from a renamed function: names do not determine its tag.
  specialized->name = "renamed";
  FILE *dump = tmpfile();
  assert(dump);
  mir_dump_program(program, dump);
  rewind(dump);
  char line[1024];
  bool found = false;
  while (fgets(line, sizeof(line), dump)) {
    if (strstr(line, "fn renamed(")) {
      assert(strstr(line, "@coro(map)"));
      assert(strstr(line, "@skip_rc"));
      found = true;
    }
  }
  assert(found);
  fclose(dump);
  mir_program_destroy(program);
  mir_arena_destroy(arena);
}

static void test_specialization_mismatch(void) {
  char source[] =
      "let generic_map = fn xs ->\n"
      "  xs |> iter |> cor_map (fn d -> d + 1.)\n"
      ";;\n"
      "let caller = fn () -> generic_map [|1., 2.|];;\n"
      "0\n";
  TICtx types = {.err_stream = stderr};
  Ast *ast = infer_source(source, &types);
  MirArena *arena = mir_arena_create();
  MirCtx ctx = {.env = types.env, .current_module = MIR_NO_MODULE};
  MirProgram *program = mir_build_program(arena, ast, &ctx);

  // Reject the missing specialization before emitting an unresolved LLVM call.
  assert(program && mir_program_had_error(program));
  mir_program_destroy(program);
  mir_arena_destroy(arena);
}

static void test_detached_builtins(void) {
  const struct {
    const char *operator;
    const char *call;
    MirPrimitiveOp op;
  } cases[] = {
      {"+", "arithmetic 12 4", MIR_OP_IADD},
      {"-", "arithmetic 12 4", MIR_OP_ISUB},
      {"*", "arithmetic 12 4", MIR_OP_IMUL},
      {"/", "arithmetic 12 4", MIR_OP_IDIV},
      {"+", "arithmetic 12. 4.", MIR_OP_FADD},
      {"-", "arithmetic 12. 4.", MIR_OP_FSUB},
      {"*", "arithmetic 12. 4.", MIR_OP_FMUL},
      {"/", "arithmetic 12. 4.", MIR_OP_FDIV},
  };

  for (size_t ci = 0; ci < sizeof(cases) / sizeof(*cases); ci++) {
    char source[128];
    snprintf(source, sizeof(source), "let arithmetic = fn a b -> a %s b;; 0",
             cases[ci].operator);
    TICtx types = {.err_stream = stderr};
    Ast *ast = infer_source(source, &types);
    MirArena *arena = mir_arena_create();
    ht table;
    MirStackFrame frame;
    mir_stack_frame_init(arena, &table, &frame, NULL);
    MirCtx ctx = {.env = types.env, .frame = &frame,
                  .current_module = MIR_NO_MODULE};
    MirProgram *program = mir_build_program(arena, ast, &ctx);
    assert(program && !mir_program_had_error(program));
    MirFunction *original = NULL;
    for (size_t i = 0; i < program->functions.len; i++) {
      MirFunction *fn = program->functions.items[i];
      if (strcmp(fn->name, "arithmetic") == 0) {
        original = fn;
      }
    }
    assert(original);
    MirSymbol symbol = {.kind = MIR_SYMBOL_FUNCTION, .type = original->type,
                        .as.function = original};
    assert(mir_ctx_bind_symbol(&ctx, "arithmetic", &symbol));

    // Loaded templates cannot retain AST or process-local builtin pointers.
    original->origin = NULL;
    for (size_t i = 0; i < original->params.len; i++) {
      original->params.items[i].origin = NULL;
    }
    for (size_t i = 0; i < original->values.len; i++) {
      original->values.items[i].origin = NULL;
    }
    size_t detached = 0;
    for (size_t bi = 0; bi < original->blocks.len; bi++) {
      MirBlock *block = original->blocks.items[bi];
      for (size_t ii = 0; ii < block->instrs.len; ii++) {
        MirInstr *instr = &block->instrs.items[ii];
        instr->origin = NULL;
        if (instr->kind == MIR_CALL && instr->data.call.builtin) {
          instr->data.call.builtin = NULL;
          detached++;
        }
      }
    }
    assert(detached > 0);

    char call[64];
    snprintf(call, sizeof(call), "%s", cases[ci].call);
    Ast *application = infer_source(call, &types);
    ctx.env = types.env;
    MirFunction *caller = mir_program_add_function(program, "caller", NULL, NULL);
    MirBuilder builder;
    mir_builder_init(&builder, program, caller);
    mir_builder_position_at_end(&builder,
                                mir_function_add_block(caller, "entry"));
    assert(mir_expr(&builder, application, &ctx) != MIR_NO_VALUE);
    assert(!mir_program_had_error(program));

    MirFunction *specialized = NULL;
    for (size_t i = 0; i < program->functions.len; i++) {
      if (program->functions.items[i]->specialization_of == original) {
        specialized = program->functions.items[i];
      }
    }
    assert(specialized);
    size_t operations = 0;
    for (size_t bi = 0; bi < specialized->blocks.len; bi++) {
      MirBlock *block = specialized->blocks.items[bi];
      for (size_t ii = 0; ii < block->instrs.len; ii++) {
        MirInstr *instr = &block->instrs.items[ii];
        assert(instr->kind != MIR_CALL);
        if (instr->kind != MIR_OP || instr->data.op.kind != MIR_OP_KIND_PRIMITIVE) {
          continue;
        }
        operations += instr->data.op.primitive == cases[ci].op;
      }
    }
    assert(operations == 1);
    mir_program_destroy(program);
    mir_arena_destroy(arena);
  }
}

int main(void) {
  initialize_builtin_types();
  test_adapter_tags();
  test_metadata_specialization();
  test_detached_builtins();
  test_specialization_mismatch();
  puts("ok mir function metadata");
  return 0;
}
