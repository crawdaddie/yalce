#include "config.h"
#include "mir/mir_codec.h"
#include "modules.h"
#include "types/builtins.h"
#include "types/inference.h"
#include "llvm/lowering.h"
#include "backend_llvm/builtin_functions.h"
#include <llvm-c/Analysis.h>
#include <llvm-c/Core.h>
#include <llvm-c/ExecutionEngine.h>
#include <llvm-c/Target.h>

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static int callback_count;

int codec_mark(void) {
  callback_count++;
  return 42;
}

static unsigned char *read_bytes(const char *path, size_t *n) {
  FILE *f = fopen(path, "rb");
  assert(f);
  assert(!fseek(f, 0, SEEK_END));
  *n = ftell(f);
  rewind(f);
  unsigned char *bytes = malloc(*n);
  assert(bytes && fread(bytes, 1, *n, f) == *n);
  fclose(f);
  return bytes;
}

static void produce(const char *path, const char *source) {
  init_module_registry();
  Ast *ast = parse_input_buffer("producer.ylc",
                                *source ? source : "import std/Math; 0");
  TICtx types = {.err_stream = stderr};
  assert(ast && infer(ast, &types));
  MirArena *arena = mir_arena_create();
  MirArena *durable = mir_arena_create();
  ht table;
  MirStackFrame frame;
  mir_stack_frame_init(arena, &table, &frame, NULL);
  frame.durable_arena = durable;
  MirCtx ctx = {
      .env = types.env, .frame = &frame, .current_module = MIR_NO_MODULE};
  MirProgram *program = mir_build_program(arena, ast, &ctx);
  assert(program && !program->had_error);
  MirModule *math = NULL;
  for (size_t i = 0; i < program->modules.len; i++) {
    MirModule *m = program->modules.items[i];
    if (m->path && strstr(m->path, "std/Math.ylc")) {
      math = m;
    }
  }
  assert(math);
  MirUnit *unit = NULL;
  assert(mir_unit_build(program, math->id, "producer.ylc", &unit) ==
         MIR_UNIT_OK);
  unsigned char *bytes = NULL;
  size_t n = 0;
  MirUnitStatus status = mir_codec_encode(unit, &bytes, &n);
  fprintf(stderr, "encode: %d (%zu bytes)\n", status, n);
  assert(status == MIR_UNIT_OK && bytes && n);
  mir_unit_free(unit);
  mir_arena_destroy(arena);
  mir_arena_destroy(durable);
  FILE *f = fopen(path, "wb");
  assert(f && fwrite(bytes, 1, n, f) == n);
  fclose(f);
  free(bytes);
}

static const MirUnitExport *find_export(const MirUnitView *v,
                                        const char *name) {
  for (size_t i = 0; i < v->export_count; i++) {
    if (!strcmp(v->exports[i].name, name)) {
      return &v->exports[i];
    }
  }
  assert(!"missing export");
  return NULL;
}

static void consume(const char *path, const char *expression) {
  size_t n;
  unsigned char *bytes = read_bytes(path, &n);
  // Existing inference variables and later caller variables must remain
  // distinct.
  int before = next_tvar()->data.T_VAR.id;
  MirDecoded *decoded = NULL;
  MirUnitStatus status = mir_codec_decode(bytes, n, &decoded);
  fprintf(stderr, "decode: %d\n", status);
  assert(status == MIR_UNIT_OK && decoded);
  free(bytes);
  const MirUnitView *v = mir_codec_view(decoded);
  const MirUnitExport *clamp = find_export(v, "clamp");
  assert(clamp->scheme->scheme_vars);
  Type *quantified = clamp->scheme->scheme_vars->type;
  assert(quantified->kind == T_VAR && quantified->data.T_VAR.id > before);
  int after = next_tvar()->data.T_VAR.id;
  assert(after > quantified->data.T_VAR.id);
  assert(clamp->scheme->type->data.T_FN.from->data.T_VAR.id ==
         quantified->data.T_VAR.id);
  assert(find_export(v, "sqrt")->target.kind == MIR_UNIT_EXTERN);
  assert(find_export(v, "PI")->target.kind == MIR_UNIT_GLOBAL);
  assert(t_num.constructor &&
         find_export(v, "PI")->type->constructor == t_num.constructor);
  assert(t_int.constructor &&
         find_export(v, "MAX_INT")->type->constructor == t_int.constructor);
  assert(t_uint64.constructor &&
         find_export(v, "u64pow")->type->data.T_FN.from->constructor ==
             t_uint64.constructor);
  MirProgram *p = mir_codec_program(decoded);
  for (size_t fi = 0; fi < v->function_count; fi++) {
    const MirFunction *f = v->functions[fi].source;
    assert(!f->origin);
    assert(!strstr(f->name, "clamp") || !f->specialization_of);
    for (size_t bi = 0; bi < f->blocks.len; bi++) {
      MirBlock *b = f->blocks.items[bi];
      for (size_t ii = 0; ii < b->instrs.len; ii++) {
        MirInstr *instr = &b->instrs.items[ii];
        assert(!instr->origin);
        if (instr->kind == MIR_OP &&
            (instr->data.op.kind == MIR_OP_KIND_GLOBAL_LOAD ||
             instr->data.op.kind == MIR_OP_KIND_GLOBAL_STORE)) {
          MirOp copy = instr->data.op;
          MirUnitRef ref;
          assert(copy.global_slot == -1);
          assert(mir_codec_global_ref(decoded, &copy, &ref) == MIR_UNIT_OK);
          assert(!strcmp(ref.module, v->identity));
        }
      }
    }
  }
  // No Math source is available from the decoder's working directory.
  assert(!chdir("/tmp"));
  TICtx types = {.env = p->type_env, .err_stream = stderr};
  Ast *ast = parse_input_buffer("consumer.ylc", expression);
  assert(ast && infer(ast, &types));
  ht table;
  MirStackFrame frame;
  mir_stack_frame_init(p->arena, &table, &frame, NULL);
  MirCtx ctx = {
      .env = types.env, .frame = &frame, .current_module = MIR_NO_MODULE};
  hti it = ht_iterator(&p->modules.items[0]->exports);
  while (ht_next(&it)) {
    assert(mir_ctx_bind_symbol(&ctx, it.key, it.value));
  }
  p->build_module = MIR_NO_MODULE;
  size_t base_count = p->functions.len;
  MirFunction *caller = mir_program_add_function(p, "$top", ast->type, NULL);
  MirBuilder builder;
  mir_builder_init(&builder, p, caller);
  mir_builder_position_at_end(&builder,
                              mir_function_add_block(caller, "entry"));
  MirValueId result = mir_expr(&builder, ast, &ctx);
  assert(result != MIR_NO_VALUE && !p->had_error);
  mir_builder_set_return(&builder, result);
  size_t specializations = 0, float_ops = 0;
  for (size_t i = base_count; i < p->functions.len; i++) {
    MirFunction *f = p->functions.items[i];
    if (!f->specialization_of) {
      continue;
    }
    specializations++;
    assert(f->definition_module == 0 &&
           f->materialization_module == MIR_NO_MODULE);
    for (size_t bi = 0; bi < f->blocks.len; bi++) {
      MirBlock *b = f->blocks.items[bi];
      for (size_t ii = 0; ii < b->instrs.len; ii++) {
        MirInstr *instr = &b->instrs.items[ii];
        if (instr->kind == MIR_OP &&
            instr->data.op.kind == MIR_OP_KIND_PRIMITIVE &&
            (instr->data.op.primitive == MIR_OP_FLT ||
             instr->data.op.primitive == MIR_OP_FGT ||
             instr->data.op.primitive == MIR_OP_FSUB ||
             instr->data.op.primitive == MIR_OP_FDIV)) {
          float_ops++;
        }
      }
    }
  }
  if (!strstr(expression, "ilog10")) {
    assert(specializations);
  }
  if (strstr(expression, "clamp") || strstr(expression, "normalize")) {
    assert(float_ops);
  }
  mir_run_passes(p);
  LLVMModuleRef module = LLVMModuleCreateWithName("decoded");
  LLVMBuilderRef llvm_builder = LLVMCreateBuilder();
  assert(lower_mir(p, module, llvm_builder));
  char *error = NULL;
  assert(!LLVMVerifyModule(module, LLVMPrintMessageAction, &error));
  LLVMDisposeMessage(error);
  error = NULL;
  LLVMDisposeBuilder(llvm_builder);
  LLVMLinkInMCJIT();
  assert(!LLVMInitializeNativeTarget());
  assert(!LLVMInitializeNativeAsmPrinter());
  LLVMExecutionEngineRef engine;
  assert(!LLVMCreateExecutionEngineForModule(&engine, module, &error));
  LLVMDisposeMessage(error);
  const char *init_name = v->functions[v->initializer].source->name;
  uint64_t init_address = LLVMGetFunctionAddress(engine, init_name);
  uint64_t top_address = LLVMGetFunctionAddress(engine, "top");
  assert(init_address && top_address);
  ((void (*)(void))(uintptr_t)init_address)();
  assert(((bool (*)(void))(uintptr_t)top_address)());
  if (strstr(expression, "chance")) {
    assert(callback_count == 1);
  }
  LLVMDisposeExecutionEngine(engine);
  mir_codec_free(decoded);
}

static unsigned read_u32(const unsigned char *p) {
  return (unsigned)p[0] | (unsigned)p[1] << 8 | (unsigned)p[2] << 16 |
         (unsigned)p[3] << 24;
}

static void rejected(const unsigned char *bytes, size_t n) {
  MirDecoded *d = (MirDecoded *)bytes;
  assert(mir_codec_decode(bytes, n, &d) != MIR_UNIT_OK);
  assert(!d);
}

static void corruption(const char *path) {
  size_t n;
  unsigned char *bytes = read_bytes(path, &n);
  rejected(bytes, 0);
  rejected(bytes, 7);
  rejected(bytes, n / 2);
  rejected(bytes, n - 1);
  unsigned char old = bytes[4];
  bytes[4] = 255;
  rejected(bytes, n);
  bytes[4] = old;
  // Unknown builtin identities are incompatible, even with valid syntax.
  for (size_t i = 0; i + 6 <= n; i++) {
    if (read_u32(bytes + i) != 2 || bytes[i + 4] != '>' || bytes[i + 5]) {
      continue;
    }
    bytes[i + 4] = '?';
    rejected(bytes, n);
    bytes[i + 4] = '>';
    break;
  }
  // First function's definition index follows its symbolic module and name.
  size_t offset = 8;
  offset += 4 + read_u32(bytes + offset);
  unsigned operators = read_u32(bytes + offset);
  offset += 4;
  for (unsigned i = 0; i < operators; i++) {
    offset += 4 + read_u32(bytes + offset);
  }
  offset += 4 + 4 + 4 + 4;
  offset += 4 + read_u32(bytes + offset);
  offset += 4 + read_u32(bytes + offset);
  memset(bytes + offset, 255, 4);
  rejected(bytes, n);
  free(bytes);
}

// A small graph isolates aliasing, recursive declarations and binary strings.
static unsigned char *graph_fixture(size_t *length) {
  MirArena *arena = mir_arena_create();
  MirProgram p = {.arena = arena,
                  .generation = 1,
                  .root_module = MIR_NO_MODULE,
                  .build_module = 0};
  Type variable = *next_tvar();
  variable.alias = "codec_variable";
  TypeEnv decl = {.name = "Node", .md.type = BT_TYPE_DECL};
  Type recursive = {.kind = T_RECURSIVE_REF,
                    .data.T_RECURSIVE_REF = {.name = "Node", .decl = &decl}};
  Type *node_args[] = {&recursive};
  Type node = TCONS("Node", 1, &recursive);
  node.data.T_CONS.args = node_args;
  decl.type = &node;
  Type captures = TTUPLE(1, &variable);
  Type signature = MAKE_FN_TYPE_2(&variable, &variable);
  signature.alias = "codec_signature";
  signature.closure_meta = &captures;
  TypeList quantified = {.type = &variable};
  TypeEnv scheme = {.name = "identity",
                    .type = &signature,
                    .scheme_vars = &quantified,
                    .md.type = BT_FUNCTION,
                    .next = &decl};
  Type module_type = {.kind = T_MODULE, .data.T_MODULE.env = &scheme};
  MirModule module = {.id = 0,
                      .path = "codec_fixture",
                      .type = &module_type,
                      .parent = MIR_NO_MODULE};
  MirModule *modules[] = {&module};
  p.modules = (MirModuleVec){.items = modules, .len = 1, .cap = 1};
  ht_init(&module.exports);
  MirFunction *init = mir_program_add_function(&p, "init", &t_void, NULL);
  MirBuilder builder;
  mir_builder_init(&builder, &p, init);
  mir_builder_position_at_end(&builder, mir_function_add_block(init, "entry"));
  MirValueId unit_value = mir_emit_const(
      &builder, (MirConst){.kind = MIR_CONST_KIND_VOID}, &t_void, NULL);
  mir_builder_set_return(&builder, unit_value);
  MirFunction *fn = mir_program_add_function(&p, "identity", &signature, NULL);
  MirValueId arg = mir_function_add_param(fn, "value", &variable, NULL);
  mir_builder_init(&builder, &p, fn);
  mir_builder_position_at_end(&builder, mir_function_add_block(fn, "entry"));
  const char binary[] = {'a', 0, 'b'};
  MirConst string = {
      .kind = MIR_CONST_KIND_STRING,
      .as.string_value = {.chars = binary, .len = sizeof(binary)}};
  mir_emit_const(&builder, string, &t_string, NULL);
  mir_builder_set_return(&builder, arg);
  MirSymbol function = {
      .kind = MIR_SYMBOL_FUNCTION, .type = &signature, .as.function = fn};
  MirSymbol type = {.kind = MIR_SYMBOL_TYPE, .type = &node};
  assert(ht_set(&module.exports, "identity", &function));
  assert(ht_set(&module.exports, "Node", &type));
  MirUnit *unit = NULL;
  assert(mir_unit_build(&p, 0, "caller", &unit) == MIR_UNIT_OK);
  unsigned char *bytes = NULL;
  assert(mir_codec_encode(unit, &bytes, length) == MIR_UNIT_OK);
  signature.constructor = &signature;
  unsigned char *invalid = NULL;
  size_t invalid_size = 0;
  assert(mir_codec_encode(unit, &invalid, &invalid_size) == MIR_UNIT_UNSUPPORTED);
  assert(!invalid);
  mir_unit_free(unit);
  ht_destroy(&module.exports);
  mir_arena_destroy(arena);
  return bytes;
}

static size_t find_bytes(const unsigned char *bytes, size_t n,
                         const void *needle, size_t size) {
  for (size_t i = 0; i + size <= n; i++) {
    if (!memcmp(bytes + i, needle, size)) {
      return i;
    }
  }
  assert(!"missing wire field");
  return 0;
}

static void write_u32(unsigned char *bytes, unsigned value) {
  for (unsigned i = 0; i < 4; i++) {
    bytes[i] = value >> (i * 8);
  }
}

static void bad_graph(unsigned char *bytes, size_t n) {
  const char signature[] = "codec_signature";
  const char variable[] = "codec_variable";
  size_t signature_at = find_bytes(bytes, n, signature, sizeof(signature));
  size_t variable_at = find_bytes(bytes, n, variable, sizeof(variable));
  // Graph ID, node tag, type tag and text length precede each alias.
  unsigned signature_id = read_u32(bytes + signature_at - 16);
  unsigned variable_id = read_u32(bytes + variable_at - 16);
  unsigned char refs[16] = {0};
  write_u32(refs, variable_id);
  write_u32(refs + 4, variable_id);
  size_t to_at = find_bytes(bytes, n, refs, sizeof(refs)) + 4;
  write_u32(bytes + to_at, signature_id);
  rejected(bytes, n); // A function return type cannot be itself.
  write_u32(bytes + to_at, variable_id);
  write_u32(bytes + to_at, UINT32_MAX);
  rejected(bytes, n);
  write_u32(bytes + to_at, variable_id);
  unsigned old = read_u32(bytes + signature_at - 8);
  write_u32(bytes + signature_at - 8, UINT32_MAX);
  rejected(bytes, n);
  write_u32(bytes + signature_at - 8, old);
  unsigned char term[28] = {0};
  write_u32(term, MIR_TERM_RETURN);
  for (unsigned i = 2; i < 6; i++) {
    write_u32(term + i * 4, UINT32_MAX);
  }
  size_t term_at = find_bytes(bytes, n, term, sizeof(term));
  write_u32(bytes + term_at + 4, 99999);
  rejected(bytes, n); // Invalid value reference.
  write_u32(bytes + term_at + 4, 0);
  write_u32(bytes + term_at, MIR_TERM_BR);
  rejected(bytes, n); // Invalid control-flow target.
  write_u32(bytes + term_at, MIR_TERM_RETURN);
}

static void test_graph(void) {
  size_t n;
  unsigned char *bytes = graph_fixture(&n);
  MirDecoded *d = NULL;
  assert(mir_codec_decode(bytes, n, &d) == MIR_UNIT_OK);
  const MirUnitView *v = mir_codec_view(d);
  const MirUnitExport *identity = find_export(v, "identity");
  const Type *type = identity->type;
  assert(type->data.T_FN.from == type->data.T_FN.to);
  assert(type->data.T_FN.from == identity->scheme->scheme_vars->type);
  assert(type->closure_meta->data.T_CONS.args[0] == type->data.T_FN.from);
  const Type *node = find_export(v, "Node")->type;
  assert(node->data.T_CONS.args[0]->data.T_RECURSIVE_REF.decl->type == node);
  const MirFunction *f = v->functions[identity->target.index].source;
  MirConst string = f->blocks.items[0]->instrs.items[0].data.const_value;
  assert(string.kind == MIR_CONST_KIND_STRING &&
         string.as.string_value.len == 3);
  assert(!memcmp(string.as.string_value.chars, "a\0b", 3));
  mir_codec_free(d);

  assert(mir_codec_inspect(bytes, n, &d) == MIR_UNIT_OK);
  assert(find_export(mir_codec_view(d), "identity"));
  assert(!mir_codec_program(d));
  mir_codec_free(d);

  bad_graph(bytes, n);
  // Every truncated prefix must fail without publishing a partial graph.
  for (size_t i = 0; i < n; i++) {
    rejected(bytes, i);
  }
  free(bytes);
}

static void test_destination(void) {
  size_t child_size;
  unsigned char *child_bytes = graph_fixture(&child_size);
  MirDecoded *producer = NULL, *destination = NULL, *decoded = NULL;
  assert(mir_codec_decode(child_bytes, child_size, &producer) == MIR_UNIT_OK);
  assert(mir_codec_decode(child_bytes, child_size, &destination) == MIR_UNIT_OK);
  MirProgram *program = mir_codec_program(producer);
  MirProgram *imports = mir_codec_program(destination);
  MirFunction *template = program->functions.items[1];
  Type *signature = template->type;
  TypeEnv child_env = {.name = "Child", .type = program->modules.items[0]->type};
  TypeEnv apply_env = {.name = "apply", .type = signature, .next = &child_env};
  Type parent_type = {.kind = T_MODULE, .data.T_MODULE.env = &apply_env};
  MirModule parent = {.id = 1, .path = "parent_fixture", .type = &parent_type,
                       .parent = MIR_NO_MODULE};
  MirModule *modules[] = {program->modules.items[0], &parent};
  program->modules = (MirModuleVec){.items = modules, .len = 2, .cap = 2};
  program->build_module = parent.id;
  ht_init(&parent.exports);
  MirFunction *init = mir_program_add_function(program, "parent_init", &t_void, NULL);
  parent.init = init->id;
  MirBuilder builder;
  mir_builder_init(&builder, program, init);
  mir_builder_position_at_end(&builder, mir_function_add_block(init, "entry"));
  mir_fn_ref(&builder, signature, NULL, template);
  MirValueId unit_value = mir_const_void(&builder, &t_void, NULL);
  mir_builder_set_return(&builder, unit_value);
  MirFunction *apply = mir_program_add_function(program, "parent_apply", signature, NULL);
  apply->definition_module = 0;
  apply->specialization_of = template;
  apply->specialization_type = signature;
  MirValueId arg = mir_function_add_param(apply, "arg", signature->data.T_FN.from, NULL);
  mir_builder_init(&builder, program, apply);
  mir_builder_position_at_end(&builder, mir_function_add_block(apply, "entry"));
  mir_builder_set_return(&builder, arg);
  MirSymbol apply_symbol = {.kind = MIR_SYMBOL_FUNCTION, .type = signature,
                            .owner_module = 1, .as.function = apply};
  MirSymbol child_symbol = {.kind = MIR_SYMBOL_MODULE, .type = child_env.type,
                            .owner_module = 0, .as.module = 0};
  ht_set(&parent.exports, "apply", &apply_symbol);
  ht_set(&parent.exports, "Child", &child_symbol);
  MirUnit *unit = NULL;
  assert(mir_unit_build(program, parent.id, "caller", &unit) == MIR_UNIT_OK);
  unsigned char *bytes = NULL;
  size_t size;
  assert(mir_codec_encode(unit, &bytes, &size) == MIR_UNIT_OK);
  mir_unit_free(unit);
  ht_destroy(&parent.exports);
  mir_codec_free(producer);

  // Foreign references require a destination; inspection stays non-executable.
  assert(mir_codec_decode(bytes, size, &decoded) == MIR_UNIT_UNSUPPORTED);
  assert(!decoded);
  assert(mir_codec_inspect(bytes, size, &decoded) == MIR_UNIT_OK);
  assert(!mir_codec_program(decoded));
  mir_codec_free(decoded);
  size_t prefix = imports->functions.len;
  assert(mir_codec_decode_into(bytes, size, imports, &decoded) == MIR_UNIT_OK);
  MirProgram *graph = mir_codec_program(decoded);
  assert(imports->functions.len == prefix && imports->modules.len == 1);
  assert(graph->modules.len == 2 && graph->modules.items[1]->init == prefix);
  const MirUnitView *view = mir_codec_view(decoded);
  const MirFunction *owner = view->functions[1].source;
  assert(owner->id == prefix + 1 && owner->definition_module == 0 &&
         owner->materialization_module == 1 &&
         owner->specialization_of == imports->functions.items[1]);
  const MirFunction *initializer = view->functions[0].source;
  assert(initializer->blocks.items[0]->instrs.items[0].data.fn_ref.fn ==
         imports->functions.items[1]);
  MirSymbol *alias = ht_get(&graph->modules.items[1]->exports, "Child");
  assert(alias && alias->as.module == 0);
  MirDecoded *invalid = NULL;
  assert(mir_codec_decode_into(bytes, size, graph, &invalid) == MIR_UNIT_INVALID);
  assert(!invalid);
  for (size_t i = 0; i < size; i++) {
    assert(mir_codec_decode_into(bytes, i, imports, &invalid) != MIR_UNIT_OK);
    assert(!invalid && imports->functions.len == prefix && imports->modules.len == 1);
  }
  mir_codec_free(decoded);
  mir_codec_free(destination);
  free(bytes);
  free(child_bytes);
}

static void child(const char *exe, const char *mode, const char *path,
                  const char *expression) {
  pid_t pid = fork();
  assert(pid >= 0);
  if (!pid) {
    execl(exe, exe, mode, path, expression, NULL);
    _exit(127);
  }
  int status;
  assert(waitpid(pid, &status, 0) == pid);
  assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

int main(int argc, char **argv) {
  initialize_builtin_types();
  ht native_table;
  ht_init(&native_table);
  StackFrame native_frame = {.table = &native_table};
  JITLangCtx native_ctx = {.frame = &native_frame};
  initialize_builtin_funcs(&native_ctx, NULL, NULL);
  Type unknown = t_int;
  unknown.constructor = &unknown;
  assert(!type_core_constructor(&unknown));
  ylc_config.base_libs_dir = ".";
  if (argc > 2) {
    if (!strcmp(argv[1], "write")) {
      produce(argv[2], argv[3]);
    } else if (!strcmp(argv[1], "read")) {
      consume(argv[2], argv[3]);
    } else {
      corruption(argv[2]);
    }
    return 0;
  }
  test_graph();
  test_destination();
  char path[] = "/tmp/ylc-mir-codec-XXXXXX";
  int fd = mkstemp(path);
  assert(fd >= 0);
  close(fd);
  child(argv[0], "write", path, "");
  char padded[] = "/tmp/ylc-mir-padded-XXXXXX";
  fd = mkstemp(padded);
  assert(fd >= 0);
  close(fd);
  child(argv[0], "write", padded,
        "let padding = 19; let unrelated = [|2.|]; import std/Math; 0");
  size_t base_len, padded_len;
  unsigned char *base_bytes = read_bytes(path, &base_len);
  unsigned char *padded_bytes = read_bytes(padded, &padded_len);
  assert(base_len == padded_len && !memcmp(base_bytes, padded_bytes, base_len));
  free(base_bytes);
  free(padded_bytes);
  unlink(padded);
  child(argv[0], "corrupt", path, "");
  child(argv[0], "read", path, "clamp 0. 1. 2. == 1. && PI > 3.");
  child(argv[0], "read", path, "normalize 0. 10. 5. == 0.5");
  child(argv[0], "read", path,
        "let arr = shuffle_ip [|1., 2., 3.|]; arr[0] + arr[1] + arr[2] == 6.");
  child(argv[0], "read", path, "ilog10 1000 == 3");
  child(argv[0], "read", path,
        "let codec_mark = extern fn () -> Int; chance 1. codec_mark; true");
  unlink(path);
  puts("ok typed MIR codec");
  return 0;
}
