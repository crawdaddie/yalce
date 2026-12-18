#include "llvm/module_object.h"
#include <assert.h>
#include <stdio.h>
#include "config.h"
#include "types/builtins.h"
#include "types/inference.h"
#include <llvm-c/Analysis.h>
#include <llvm-c/Core.h>
#include <llvm-c/Error.h>
#include <llvm-c/LLJIT.h>
#include <llvm-c/Target.h>
#include <llvm-c/TargetMachine.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static const char OPT_PIPELINE[] = "default<O2>";
static const char NO_OPT_PIPELINE[] = "default<O0>";

static const char CALLER_EXPR[] =
    "let x = rrand 7. 7.; match ilog10 1000 == 3 with "
    "| true -> PI + x + clamp 0. 1. 2. | _ -> 0.";
static unsigned callback_count;

// Exported for the generated caller's runtime-symbol lookup.
int object_mark(void) {
  callback_count++;
  return 42;
}

static unsigned order;
static void leaf(void) { assert(order++ == 0); }
static void left(void) { assert(order++ == 1); }
static void right(void) { assert(order++ == 2); }
static void root(void) { assert(order++ == 3); }

static void test_session(void) {
  MirNativeSession *s = mir_native_session();
  const char *leaf_dep[] = {"leaf"};
  const char *branches[] = {"left", "right"};
  assert(s);
  assert(mir_native_register(s, "root", root, branches, 2) == MIR_UNIT_OK);
  assert(mir_native_init(s, "root") == MIR_UNIT_INVALID);
  assert(order == 0);
  assert(mir_native_register(s, "leaf", leaf, NULL, 0) == MIR_UNIT_OK);
  assert(mir_native_register(s, "left", left, leaf_dep, 1) == MIR_UNIT_OK);
  assert(mir_native_register(s, "right", right, leaf_dep, 1) == MIR_UNIT_OK);
  assert(mir_native_register(s, "leaf", leaf, NULL, 0) == MIR_UNIT_OK);
  assert(mir_native_register(s, "leaf", right, NULL, 0) == MIR_UNIT_INVALID);
  assert(mir_native_init(s, "root") == MIR_UNIT_OK);
  assert(mir_native_init(s, "root") == MIR_UNIT_OK);
  assert(mir_native_init(s, "leaf") == MIR_UNIT_OK);
  assert(order == 4);
  const char *cycle[] = {"cycle"};
  assert(mir_native_register(s, "cycle", leaf, cycle, 1) == MIR_UNIT_OK);
  assert(mir_native_init(s, "cycle") == MIR_UNIT_INVALID);
  mir_native_session_free(s);
}


static void checked(LLVMErrorRef error) {
  if (error) {
    char *message = LLVMGetErrorMessage(error);
    fprintf(stderr, "%s\n", message);
    LLVMDisposeErrorMessage(message);
    abort();
  }
}

static MirObjectTarget *make_target(const char *pipeline) {
  char *triple = LLVMGetDefaultTargetTriple();
  LLVMTargetRef target;
  char *error = NULL;
  assert(!LLVMGetTargetFromTriple(triple, &target, &error));
  LLVMTargetMachineRef machine = LLVMCreateTargetMachine(target, triple, "", "",
      LLVMCodeGenLevelDefault, LLVMRelocPIC, LLVMCodeModelDefault);
  assert(machine);
  LLVMTargetDataRef data = LLVMCreateTargetDataLayout(machine);
  char *layout = LLVMCopyStringRepOfTargetData(data);
  MirObjectConfig config = {.triple = triple, .cpu = "", .features = "",
      .layout = layout, .pipeline = pipeline, .codegen = LLVMCodeGenLevelDefault,
      .relocation = LLVMRelocPIC, .code_model = LLVMCodeModelDefault};
  MirObjectTarget *result = NULL;
  checked(mir_object_target(&config, &result));
  LLVMDisposeMessage(layout);
  LLVMDisposeTargetData(data);
  LLVMDisposeTargetMachine(machine);
  LLVMDisposeMessage(triple);
  return result;
}

static MirDecoded *read_unit(const char *path) {
  FILE *f = fopen(path, "rb");
  assert(f && !fseek(f, 0, SEEK_END));
  size_t length = ftell(f);
  rewind(f);
  unsigned char *bytes = malloc(length);
  assert(bytes && fread(bytes, 1, length, f) == length);
  fclose(f);
  MirDecoded *d = NULL;
  assert(mir_codec_decode(bytes, length, &d) == MIR_UNIT_OK);
  free(bytes);
  return d;
}

static const MirUnitExport *find_export(const MirUnitView *v, const char *name) {
  for (size_t i = 0; i < v->export_count; i++) {
    if (!strcmp(v->exports[i].name, name)) {
      return &v->exports[i];
    }
  }
  abort();
}

static void build_caller(MirDecoded *d, const char *expr, unsigned padding) {
  MirProgram *p = mir_codec_program(d);
  TICtx types = {.env = p->type_env, .err_stream = stderr};
  Ast *ast = parse_input_buffer("abi-caller.ylc", expr);
  assert(ast && infer(ast, &types));
  ht table;
  MirStackFrame frame;
  mir_stack_frame_init(p->arena, &table, &frame, NULL);
  MirCtx ctx = {.env = types.env, .frame = &frame,
                .current_module = MIR_NO_MODULE};
  hti it = ht_iterator(&p->modules.items[0]->exports);
  while (ht_next(&it)) {
    assert(mir_ctx_bind_symbol(&ctx, it.key, it.value));
  }
  p->build_module = MIR_NO_MODULE;
  MirFunction *top = mir_program_add_function(p, "$top", ast->type, NULL);
  MirBuilder b;
  mir_builder_init(&b, p, top);
  MirBlock *block = mir_function_add_block(top, "entry");
  mir_builder_position_at_end(&b, block);
  // Distinct caller layouts exercise the legacy slots alongside module storage.
  for (unsigned i = 0; i < padding; i++) {
    MirValueId value = mir_emit_const(&b,
        (MirConst){.kind = MIR_CONST_KIND_INT, .as.int_value = 19 + i},
        &t_int, NULL);
    mir_emit_op1(&b, MIR_OP_KIND_GLOBAL_STORE, &t_void, NULL, value);
    MirOp *op = &block->instrs.items[block->instrs.len - 1].data.op;
    op->global_name = mir_arena_printf(p->arena, "padding_%u", i);
    op->global_slot = i;
    op->to_type = &t_int;
  }
  MirValueId result = mir_expr(&b, ast, &ctx);
  assert(result != MIR_NO_VALUE && !p->had_error);
  mir_builder_set_return(&b, result);
  mir_run_passes(p);
}

typedef struct {
  MirObject *object;
  char *initializer;
  char *pi;
} NativeObject;

// Catch writes to decoded bodies, including pass metadata and nested vectors.
static void check_owner_lower(MirNative *n, MirProgram *p, LLVMModuleRef module,
                              LLVMBuilderRef builder, const char *entry) {
  size_t function_count = p->functions.len;
  size_t size = 0;
  for (MirArenaBlock *b = p->arena->blocks; b; b = b->next) {
    size += b->used;
  }
  unsigned char *snapshot = malloc(size);
  assert(snapshot);
  size_t offset = 0;
  for (MirArenaBlock *b = p->arena->blocks; b; b = b->next) {
    memcpy(snapshot + offset, b->data, b->used);
    offset += b->used;
  }

  assert(mir_native_lower(n, MIR_NATIVE_OWNER, module, builder, entry) == MIR_UNIT_OK);

  MirArena *arena = mir_arena_create();
  ht table;
  MirStackFrame frame;
  mir_stack_frame_init(arena, &table, &frame, NULL);
  MirCtx ctx = {.imports = p, .frame = &frame, .current_module = MIR_NO_MODULE};
  MirSymbol math = {.kind = MIR_SYMBOL_MODULE, .as.module = 0,
                    .type = p->modules.items[0]->type};
  assert(mir_ctx_bind_symbol(&ctx, "Math", &math));
  Ast *ast = parse_input_buffer("abi-import.ylc", "Math.clamp 0 1 2");
  TypeEnv binding = {.name = "Math", .type = p->modules.items[0]->type};
  TICtx types = {.env = &binding, .err_stream = stderr};
  assert(ast && infer(ast, &types));
  ctx.env = types.env;
  MirProgram *caller = mir_build_program(arena, ast, &ctx);
  assert(caller && caller->imported_functions == function_count);
  mir_run_passes(caller);
  assert(!caller->had_error);
  mir_arena_destroy(arena);

  assert(p->functions.len == function_count);
  offset = 0;
  for (MirArenaBlock *b = p->arena->blocks; b; b = b->next) {
    assert(offset + b->used <= size);
    assert(!memcmp(snapshot + offset, b->data, b->used));
    offset += b->used;
  }
  assert(offset == size);
  free(snapshot);
}

static NativeObject compile_unit(const MirObjectTarget *target,
                                  const char *path, const char *revision,
                                  MirNativeRole role, const char *entry,
                                  unsigned padding, const char *expression) {
  MirDecoded *d = read_unit(path);
  const MirUnitView *v = mir_codec_view(d);
  MirNative *n = NULL;
  assert(mir_native_create(d, revision, &n) == MIR_UNIT_OK);
  MirUnitRef init = {.kind = MIR_UNIT_FUNCTION, .module = v->identity,
                     .index = v->initializer};
  NativeObject object = {
      .initializer = strdup(mir_native_symbol(n, init)),
      .pi = strdup(mir_native_symbol(n, find_export(v, "PI")->target))};
  MirNative *same = NULL, *changed = NULL;
  assert(mir_native_create(d, revision, &same) == MIR_UNIT_OK);
  assert(!strcmp(object.initializer, mir_native_symbol(same, init)));
  assert(mir_native_create(d, "changed_revision", &changed) == MIR_UNIT_OK);
  assert(strcmp(object.initializer, mir_native_symbol(changed, init)));
  mir_native_free(same);
  mir_native_free(changed);
  if (role == MIR_NATIVE_IMPORT) {
    build_caller(d, expression, padding);
  }
  LLVMModuleRef module = LLVMModuleCreateWithName(entry);
  LLVMBuilderRef builder = LLVMCreateBuilder();
  if (role == MIR_NATIVE_OWNER) {
    check_owner_lower(n, mir_codec_program(d), module, builder, entry);
  } else {
    assert(mir_native_lower(n, role, module, builder, entry) == MIR_UNIT_OK);
  }
  LLVMValueRef pi = LLVMGetNamedGlobal(module, object.pi);
  assert(pi && LLVMGetLinkage(pi) == LLVMExternalLinkage);
  assert((LLVMGetInitializer(pi) != NULL) == (role == MIR_NATIVE_OWNER));
  if (role == MIR_NATIVE_OWNER) {
    assert(!LLVMGetNamedGlobal(module, "global_storage_array"));
  }
  // Every owner body stays in the owner; generic templates have no native body.
  for (size_t i = 0; i < v->function_count; i++) {
    MirUnitRef ref = {.kind = MIR_UNIT_FUNCTION, .module = v->identity, .index = i};
    LLVMValueRef fn = LLVMGetNamedFunction(module, mir_native_symbol(n, ref));
    if (!fn) {
      continue;
    }
    if (role == MIR_NATIVE_IMPORT || is_generic(v->functions[i].source->type)) {
      assert(!LLVMCountBasicBlocks(fn));
    }
  }
  MirProgram *program = mir_codec_program(d);
  for (size_t i = v->function_count; i < program->functions.len; i++) {
    const MirFunction *fn = program->functions.items[i];
    if (fn->is_extern || !strcmp(fn->name, "$top")) {
      continue;
    }
    // Renaming makes every newly demanded function private to this partition.
    assert(!LLVMGetNamedFunction(module, fn->name));
  }
  for (LLVMValueRef fn = LLVMGetFirstFunction(module); fn;
       fn = LLVMGetNextFunction(fn)) {
    const char *name = LLVMGetValueName(fn);
    if (strstr(name, "ylc_module_v1_c_")) {
      assert(LLVMGetLinkage(fn) == LLVMInternalLinkage);
    }
  }
  checked(mir_object_compile(target, n, role, entry, &object.object));
  size_t size = 0;
  const void *bytes = mir_object_bytes(object.object, &size);
  assert(bytes && size);
  MirObject *restored = NULL;
  checked(mir_object_restore(target, bytes, size, &restored));
  mir_object_free(object.object);
  object.object = restored;
  LLVMDisposeBuilder(builder);
  LLVMDisposeModule(module);
  mir_native_free(n);
  mir_codec_free(d);
  return object;
}

static uintptr_t lookup(LLVMOrcLLJITRef jit, const char *name) {
  LLVMOrcExecutorAddress address;
  checked(LLVMOrcLLJITLookup(jit, &address, name));
  assert(address);
  return address;
}

static void free_object(NativeObject object) {
  mir_object_free(object.object);
  free(object.initializer);
  free(object.pi);
}

// Portable templates may name concrete helpers through closure/coroutine metadata.
static void test_helper_refs(const char *path) {
  MirDecoded *d = read_unit(path);
  const MirUnitView *v = mir_codec_view(d);
  MirNative *n = NULL;
  assert(mir_native_create(d, "helper_revision", &n) == MIR_UNIT_OK);
  LLVMModuleRef empty = LLVMModuleCreateWithName("missing_top");
  LLVMBuilderRef empty_builder = LLVMCreateBuilder();
  assert(mir_native_lower(n, MIR_NATIVE_IMPORT, empty, empty_builder, "owner") ==
         MIR_UNIT_INVALID);
  LLVMDisposeBuilder(empty_builder);
  LLVMDisposeModule(empty);
  // Foreign ownership remains explicit until a destination resolver exists.
  MirUnitView *mutable_view = (MirUnitView *)v;
  MirUnitView saved = *v;
  MirUnitRef foreign = {.kind = MIR_UNIT_FUNCTION, .module = "foreign"};
  mutable_view->dependencies = &foreign;
  mutable_view->dependency_count = 1;
  MirNative *unsupported = NULL;
  assert(mir_native_create(d, "revision", &unsupported) == MIR_UNIT_UNSUPPORTED);
  assert(!unsupported && !mir_native_symbol(n, foreign));
  *mutable_view = saved;
  build_caller(d, "()", 0);
  LLVMBuilderRef builder = LLVMCreateBuilder();
  LLVMModuleRef module = LLVMModuleCreateWithName("helpers");
  assert(mir_native_lower(n, MIR_NATIVE_OWNER, module, builder, "owner") ==
         MIR_UNIT_OK);
  size_t helper = v->function_count;
  for (size_t i = 0; i < v->function_count; i++) {
    MirUnitRef ref = {.kind = MIR_UNIT_FUNCTION, .module = v->identity,
                      .index = i};
    LLVMValueRef fn = LLVMGetNamedFunction(module, mir_native_symbol(n, ref));
    if (fn && LLVMGetLinkage(fn) == LLVMInternalLinkage) {
      helper = i;
      break;
    }
  }
  assert(helper < v->function_count);
  LLVMDisposeModule(module);
  const MirFunction *generic =
      v->functions[find_export(v, "clamp")->target.index].source;
  MirBlock *block = generic->blocks.items[0];
  size_t original_count = block->instrs.len;
  MirInstr instr = {.kind = MIR_CONSTRUCT};
  instr.data.construct.kind = MIR_CONSTRUCT_CLOSURE;
  instr.data.construct.impl_fn = v->functions[helper].source->id;
  mir_instr_vec_push(mir_codec_program(d)->arena, &block->instrs, instr);
  MirInstrKind kinds[] = {MIR_CONSTRUCT, MIR_CORO_NEW, MIR_CORO_NEXT,
                          MIR_CORO_RESET};
  for (size_t i = 0; i < sizeof(kinds) / sizeof(*kinds); i++) {
    MirInstr *ref = &block->instrs.items[original_count];
    if (i) {
      *ref = (MirInstr){.kind = kinds[i]};
      ref->data.call.specialized_fn =
          mir_codec_program(d)->functions.items[helper];
    }
    module = LLVMModuleCreateWithName("helper_ref");
    assert(mir_native_lower(n, MIR_NATIVE_OWNER, module, builder, "owner") ==
           MIR_UNIT_OK);
    MirUnitRef target = {.kind = MIR_UNIT_FUNCTION, .module = v->identity,
                         .index = helper};
    LLVMValueRef fn = LLVMGetNamedFunction(module, mir_native_symbol(n, target));
    assert(fn && LLVMGetLinkage(fn) == LLVMExternalLinkage);
    LLVMDisposeModule(module);
  }
  block->instrs.len = original_count;
  LLVMDisposeBuilder(builder);
  mir_native_free(n);
  mir_codec_free(d);
}

static void expect_error(LLVMErrorRef error, const char *part) {
  assert(error);
  char *message = LLVMGetErrorMessage(error);
  if (!strstr(message, part)) {
    fprintf(stderr, "expected %s in: %s\n", part, message);
    abort();
  }
  LLVMDisposeErrorMessage(message);
}

static void test_object_failures(const char *path) {
  MirObjectTarget *target = make_target(OPT_PIPELINE);
  MirObjectTarget *bad = make_target("not-a-pass");
  MirDecoded *decoded = read_unit(path);
  MirNative *native = NULL;
  assert(mir_native_create(decoded, "failure_revision", &native) == MIR_UNIT_OK);
  MirObject *object = NULL;
  LLVMErrorRef malformed = mir_object_restore(target, "invalid", 7, &object);
  assert(malformed && !object);
  LLVMConsumeError(malformed);
  // Failed optimization returns no bytes and preserves reusable typed bodies.
  expect_error(mir_object_compile(bad, native, MIR_NATIVE_OWNER, "owner", &object),
               "not-a-pass");
  assert(!object);
  checked(mir_object_compile(target, native, MIR_NATIVE_OWNER, "owner", &object));
  const MirObject *objects[] = {object};
  const char *roots[] = {"owner"};
  LLVMOrcLLJITRef jit = NULL;
  expect_error(mir_object_link(bad, objects, 1, roots, 1, &jit), "mismatch");
  assert(!jit);
  const char *missing[] = {"missing_object_entry"};
  expect_error(mir_object_link(target, objects, 1, missing, 1, &jit), "missing");
  assert(!jit);
  // Failed materialization never poisons the next namespace or consumes bytes.
  checked(mir_object_link(target, objects, 1, roots, 1, &jit));
  ((void (*)(void))lookup(jit, "owner"))();
  checked(LLVMOrcDisposeLLJIT(jit));
  mir_object_free(object);
  object = NULL;
  LLVMModuleRef module = LLVMModuleCreateWithName("mismatch");
  LLVMSetTarget(module, "unknown-unknown-unknown");
  expect_error(mir_object_emit(target, module, &object), "mismatch");
  assert(!object && !strcmp(LLVMGetTarget(module), "unknown-unknown-unknown"));
  LLVMSetTarget(module, "");
  LLVMSetDataLayout(module, "e-p:16:16");
  expect_error(mir_object_emit(target, module, &object), "mismatch");
  assert(!object);
  LLVMSetDataLayout(module, "");
  checked(mir_object_emit(target, module, &object));
  assert(!*LLVMGetTarget(module) && !*LLVMGetDataLayoutStr(module));
  mir_object_free(object);
  LLVMDisposeModule(module);
  mir_native_free(native);
  mir_codec_free(decoded);
  mir_object_target_free(bad);
  mir_object_target_free(target);
}

static void test_target_settings(void) {
  char *triple = LLVMGetDefaultTargetTriple();
  char *cpu = LLVMGetHostCPUName();
  char *features = LLVMGetHostCPUFeatures();
  LLVMTargetRef target;
  char *message = NULL;
  assert(!LLVMGetTargetFromTriple(triple, &target, &message));
  LLVMTargetMachineRef machine = LLVMCreateTargetMachine(target, triple, "", "",
      LLVMCodeGenLevelDefault, LLVMRelocPIC, LLVMCodeModelDefault);
  LLVMTargetDataRef data = LLVMCreateTargetDataLayout(machine);
  char *layout = LLVMCopyStringRepOfTargetData(data);
  MirObjectConfig base = {.triple = triple, .cpu = "", .features = "",
      .layout = layout, .pipeline = OPT_PIPELINE,
      .codegen = LLVMCodeGenLevelDefault, .relocation = LLVMRelocPIC,
      .code_model = LLVMCodeModelDefault};
  MirObjectTarget *original = NULL;
  checked(mir_object_target(&base, &original));
  MirObjectConfig variants[] = {base, base, base, base, base};
  variants[0].cpu = cpu;
  variants[1].features = features;
  variants[2].codegen = LLVMCodeGenLevelNone;
  variants[3].relocation = LLVMRelocStatic;
  variants[4].code_model = LLVMCodeModelSmall;
  for (size_t i = 0; i < sizeof(variants) / sizeof(*variants); i++) {
    MirObjectTarget *changed = NULL;
    checked(mir_object_target(&variants[i], &changed));
    assert(strcmp(mir_object_settings(original), mir_object_settings(changed)));
    mir_object_target_free(changed);
  }
  MirObjectTarget *bad = NULL;
  base.layout = "e-p:16:16";
  expect_error(mir_object_target(&base, &bad), "layout mismatch");
  assert(!bad);
  base.layout = layout;
  base.triple = "unknown-unknown-unknown";
  expect_error(mir_object_target(&base, &bad), "target");
  assert(!bad);
  mir_object_target_free(original);
  LLVMDisposeMessage(layout);
  LLVMDisposeTargetData(data);
  LLVMDisposeTargetMachine(machine);
  LLVMDisposeMessage(triple);
  LLVMDisposeMessage(cpu);
  LLVMDisposeMessage(features);
}

static void test_object_identity(void) {
  MirObjectTarget *target = make_target(OPT_PIPELINE);
  MirObjectTarget *same = make_target(OPT_PIPELINE);
  MirObjectTarget *changed = make_target(NO_OPT_PIPELINE);
  assert(!strcmp(mir_object_settings(target), mir_object_settings(same)));
  assert(strcmp(mir_object_settings(target), mir_object_settings(changed)));
  MirObjectIdentity id = {.typed_unit = "typed:revision", .dependencies = "",
      .compiler = "compiler", .runtime = "runtime", .entry = "owner",
      .role = MIR_NATIVE_OWNER};
  char *key = NULL, *other = NULL;
  checked(mir_object_key(target, &id, &key));
  checked(mir_object_key(same, &id, &other));
  assert(!strcmp(key, other));
  free(other);
  checked(mir_object_key(changed, &id, &other));
  assert(strcmp(key, other));
  free(other);
  const char **fields[] = {&id.typed_unit, &id.dependencies, &id.compiler,
                           &id.runtime, &id.entry};
  for (size_t i = 0; i < sizeof(fields) / sizeof(*fields); i++) {
    const char *saved = *fields[i];
    *fields[i] = "different";
    checked(mir_object_key(target, &id, &other));
    assert(strcmp(key, other));
    free(other);
    *fields[i] = saved;
  }
  id.role = MIR_NATIVE_IMPORT;
  checked(mir_object_key(target, &id, &other));
  assert(strcmp(key, other));
  free(other);
  free(key);
  mir_object_target_free(target);
  mir_object_target_free(same);
  mir_object_target_free(changed);
}

static void native_test(const char *path) {
  // Decode in a process and working directory without the producer's Math AST.
  assert(!chdir("/tmp"));
  assert(!LLVMInitializeNativeTarget());
  assert(!LLVMInitializeNativeAsmPrinter());
  test_helper_refs(path);
  test_object_failures(path);
  test_object_identity();
  test_target_settings();
  MirObjectTarget *target = make_target(OPT_PIPELINE);
  NativeObject owner = compile_unit(target, path, "revision_1", MIR_NATIVE_OWNER,
                                     "math_owner", 0, NULL);
  NativeObject caller1 = compile_unit(target, path, "revision_1", MIR_NATIVE_IMPORT,
                                       "caller_one", 1, CALLER_EXPR);
  NativeObject caller2 = compile_unit(target, path, "revision_1", MIR_NATIVE_IMPORT,
                                       "caller_two", 5, CALLER_EXPR);
  NativeObject changed = compile_unit(target, path, "revision_2", MIR_NATIVE_OWNER,
                                       "changed_owner", 0, NULL);
  const char *generic_names[] = {"normalize_call", "double_array_call",
                                 "int_array_call", "callback_call"};
  const char *generic_exprs[] = {
      "normalize 0. 10. 5. == 0.5 && PI > 3.",
      "let a = shuffle_ip [|1., 2., 3.|]; a[0] + a[1] + a[2] == 6. && PI > 3.",
      "let a = shuffle_ip [|1, 2, 3|]; a[0] + a[1] + a[2] == 6 && PI > 3.",
      "let object_mark = extern fn () -> Int; chance 1. object_mark; PI > 3."};
  enum { GENERIC_COUNT = sizeof(generic_names) / sizeof(*generic_names) };
  NativeObject generic[GENERIC_COUNT];
  for (size_t i = 0; i < GENERIC_COUNT; i++) {
    generic[i] = compile_unit(target, path, "revision_1", MIR_NATIVE_IMPORT,
                              generic_names[i], 0, generic_exprs[i]);
  }
  LLVMOrcLLJITRef failed = NULL;
  const MirObject *incomplete[] = {caller1.object};
  const char *caller_root[] = {"caller_one"};
  expect_error(mir_object_link(target, incomplete, 1, caller_root, 1, &failed),
               "Failed to materialize");
  assert(!failed);
  const MirObject *duplicate[] = {owner.object, owner.object};
  const char *owner_root[] = {owner.initializer};
  expect_error(mir_object_link(target, duplicate, 2, owner_root, 1, &failed),
               "duplicate definition");
  assert(!failed);
  for (unsigned run = 0; run < 2; run++) {
    LLVMOrcLLJITRef jit = NULL;
    enum { BASE_COUNT = 4, OBJECT_COUNT = BASE_COUNT + GENERIC_COUNT };
    const MirObject *objects[OBJECT_COUNT] = {
        owner.object, caller1.object, caller2.object, changed.object};
    const char *roots[OBJECT_COUNT] = {
        owner.initializer, "caller_one", "caller_two", changed.initializer};
    for (size_t i = 0; i < GENERIC_COUNT; i++) {
      objects[BASE_COUNT + i] = generic[i].object;
      roots[BASE_COUNT + i] = generic_names[i];
    }
    checked(mir_object_link(target, objects, OBJECT_COUNT, roots, OBJECT_COUNT,
                            &jit));
    double *pi = (double *)lookup(jit, owner.pi);
    double *new_pi = (double *)lookup(jit, changed.pi);
    assert(*pi == 0. && *new_pi == 0. && pi != new_pi);
    void (*init)(void) = (void (*)(void))lookup(jit, owner.initializer);
    MirNativeSession *s = mir_native_session();
    assert(mir_native_register(s, owner.initializer, init, NULL, 0) == MIR_UNIT_OK);
    assert(mir_native_init(s, owner.initializer) == MIR_UNIT_OK);
    assert(*pi > 3. && *pi < 4. && *new_pi == 0.);
    callback_count = 0;
    for (size_t i = 0; i < GENERIC_COUNT; i++) {
      assert(((bool (*)(void))lookup(jit, generic_names[i]))());
    }
    assert(callback_count == 1);
    double (*one)(void) = (double (*)(void))lookup(jit, "caller_one");
    double (*two)(void) = (double (*)(void))lookup(jit, "caller_two");
    assert(one() == *pi + 8. && two() == *pi + 8.);
    *pi = 9.;
    assert(mir_native_init(s, owner.initializer) == MIR_UNIT_OK);
    assert(one() == 17. && two() == 17.);
    void (*new_init)(void) = (void (*)(void))lookup(jit, changed.initializer);
    assert(mir_native_register(s, changed.initializer, new_init, NULL, 0) ==
           MIR_UNIT_OK);
    assert(mir_native_init(s, changed.initializer) == MIR_UNIT_OK);
    assert(*new_pi > 3. && *new_pi < 4. && *pi == 9.);
    assert(one() == 17. && two() == 17.);
    mir_native_session_free(s);
    checked(LLVMOrcDisposeLLJIT(jit));
  }
  free_object(owner);
  free_object(caller1);
  free_object(caller2);
  free_object(changed);
  for (size_t i = 0; i < GENERIC_COUNT; i++) {
    free_object(generic[i]);
  }
  mir_object_target_free(target);
}

static void child(const char *exe, const char *mode, const char *path) {
  pid_t pid = fork();
  assert(pid >= 0);
  if (!pid) {
    execl(exe, exe, mode, path, "", NULL);
    _exit(127);
  }
  int status;
  assert(waitpid(pid, &status, 0) == pid);
  assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

int main(int argc, char **argv) {
  initialize_builtin_types();
  ylc_config.base_libs_dir = ".";
  if (argc > 2) {
    native_test(argv[2]);
    return 0;
  }
  test_session();
  char path[] = "/tmp/ylc-module-abi-XXXXXX";
  int fd = mkstemp(path);
  assert(fd >= 0);
  close(fd);
  child("build/test_mir_codec", "write", path);
  child(argv[0], "read", path);
  child(argv[0], "read", path);
  unlink(path);
  puts("ok module ABI objects and session");
  return 0;
}
