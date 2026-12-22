#include "module_cache.h"
#include "module_store.h"
#include "module_graph.h"
#include "config.h"
#include "input.h"
#include "modules.h"
#include "llvm/module_object.h"
#include "types/builtins.h"
#include "ylc_datatypes.h"
#include <llvm-c/Core.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>

typedef enum { LOAD_LOOKUP, LOAD_SOURCE, LOAD_READY, LOAD_FAILED } LoadState;
typedef struct {
  LoadState state;
  YLCModule *module;
  const char *key;
  unsigned char *bytes;
  size_t size;
  MirObject *object;
  MirDecoded *decoded;
  MirNative *native;
  const char *initializer;
  unsigned hits, parses, inferences, builds, natives, decodes;
} CacheUnit;
typedef struct {
  CacheUnit *units;
  size_t count;
  MirObjectTarget *target;
  MirProgram *imports;
  MirDecoded **arenas;
  size_t arena_count;
  MirNative **mappings;
  MirNativeSession *session;
  const char *reason;
  bool debug;
  LLVMOrcLLJITRef host;
  ModuleGraph **graphs;
  size_t graph_count;
  MirArena **callers;
  size_t caller_count;
} ModuleCache;

// Compiler and initializer dispatch share the current session on the host thread.
static ModuleCache *active;
enum { SESSION_MODULE_LIMIT = 256 };
static const char OWNER_PREFIX[] = "__ylc_owner_";
static const char INIT_BRIDGE[] = "ylc_cached_module_init";

// Dispatch by revision at the import site, including imports inside owners.
void ylc_cached_module_init(_String key) {
  if (!active || !active->session) {
    return;
  }
  for (size_t i = 0; i < active->count; i++) {
    CacheUnit *unit = &active->units[i];
    if (strlen(unit->key) == (size_t)key.size &&
        !memcmp(unit->key, key.chars + key.offset, key.size)) {
      mir_native_init(active->session, unit->initializer);
      return;
    }
  }
}

static bool llvm_failed(LLVMErrorRef error) {
  if (!error) {
    return false;
  }
  char *message = LLVMGetErrorMessage(error);
  if (active && active->debug) {
    fprintf(stderr, "module-cache bypass: %s\n", message);
  }
  LLVMDisposeErrorMessage(message);
  return true;
}

static bool cache_fail(const char *reason) {
  active->reason = reason;
  return false;
}

static bool unit_fail(CacheUnit *unit, const char *reason) {
  if (active->debug) {
    fprintf(stderr, "module-cache bypass %s reason=%s\n", unit->module->path, reason);
  }
  return cache_fail(reason);
}

static CacheUnit *find_unit(const char *path) {
  for (size_t i = 0; path && i < active->count; i++) {
    CacheUnit *unit = &active->units[i];
    if (!strcmp(unit->module->path, path)) {
      return unit;
    }
  }
  return NULL;
}

static bool decode_unit(CacheUnit *unit) {
  MirDecoded *decoded = NULL;
  if (mir_codec_decode_into(unit->bytes, unit->size, active->imports,
                             &decoded) != MIR_UNIT_OK) {
    return unit_fail(unit, "unsupported typed unit");
  }
  const MirUnitView *view = mir_codec_view(decoded);
  if (strcmp(view->identity, unit->module->path)) {
    mir_codec_free(decoded);
    return unit_fail(unit, "module identity mismatch");
  }
  MirDecoded **arenas = realloc(active->arenas,
      (active->arena_count + 1) * sizeof(*arenas));
  if (!arenas) {
    mir_codec_free(decoded);
    return cache_fail("graph allocation failed");
  }
  active->arenas = arenas;
  active->arenas[active->arena_count++] = decoded;
  unit->decoded = decoded;
  unit->decodes++;
  active->imports = mir_codec_program(decoded);
  return true;
}

static void publish_type(CacheUnit *unit) {
  MirProgram *program = mir_codec_program(unit->decoded);
  MirModule *module = NULL;
  for (size_t i = 0; i < program->modules.len; i++) {
    MirModule *candidate = program->modules.items[i];
    if (candidate->path && !strcmp(candidate->path, unit->module->path)) {
      module = candidate;
      break;
    }
  }
  if (!module) {
    return;
  }
  YLCModule *mod = unit->module;
  mod->type = module->type;
  mod->env = module->type->data.T_MODULE.env;
  mod->ast = Ast_new(AST_MODULE);
  mod->ast->type = mod->type;
  mod->custom_binops = NULL;
  const MirUnitView *view = mir_codec_view(unit->decoded);
  for (size_t i = view->operator_count; i; i--) {
    custom_binops_t *op = t_alloc(sizeof(*op));
    op->binop = view->operators[i - 1];
    op->next = mod->custom_binops;
    mod->custom_binops = op;
  }
}

static bool init_wrapper(MirProgram *program, MirFunction *init,
                          CacheUnit *unit) {
  Type *signature = type_fn(&t_string, &t_void);
  MirFunction *bridge = mir_program_add_extern_function(program, INIT_BRIDGE,
                                                        signature, NULL);
  if (!bridge) {
    return false;
  }
  init->blocks.len = 0;
  init->values.len = 0;
  MirBuilder builder;
  mir_builder_init(&builder, program, init);
  mir_builder_position_at_end(&builder, mir_function_add_block(init, "entry"));
  MirValueId callee = mir_fn_ref(&builder, signature, NULL, bridge);
  MirValueId key = mir_const_string(&builder, &t_string, NULL,
                                    unit->key, strlen(unit->key));
  MirInstr call = mir_make_instr(MIR_CALL, &t_void, NULL);
  mir_emit_call_init(&call, callee, NULL, signature);
  mir_value_id_vec_push(program->arena, &call.data.call.operands, key);
  if (mir_builder_append_instr(&builder, call) == MIR_NO_VALUE) {
    return false;
  }
  mir_builder_set_return(&builder, mir_const_void(&builder, &t_void, NULL));
  return true;
}

static bool bind_initializers(MirProgram *program, size_t imported,
                               MirModuleId owner) {
  for (size_t i = imported; i < program->modules.len; i++) {
    MirModule *module = program->modules.items[i];
    CacheUnit *unit = find_unit(module->path);
    if (!unit || module->id == owner || module->init >= program->functions.len) {
      continue;
    }
    MirFunction *init = program->functions.items[module->init];
    if (!init_wrapper(program, init, unit)) {
      return false;
    }
    // Import wrappers are code demanded by the enclosing module, not the child.
    init->definition_module = owner;
    init->materialization_module = owner;
  }
  return true;
}

static bool capture(CacheUnit *unit) {
  unit->inferences++;
  Ast *import = Ast_new(AST_IMPORT);
  import->data.AST_IMPORT.identifier = "cached";
  import->data.AST_IMPORT.fully_qualified_name = unit->module->path;
  import->type = unit->module->type;
  MirArena *arena = mir_arena_create();
  MirArena *durable = mir_arena_create();
  ht table;
  MirStackFrame frame;
  mir_stack_frame_init(arena, &table, &frame, NULL);
  frame.durable_arena = durable;
  MirCtx ctx = {.frame = &frame, .current_module = MIR_NO_MODULE,
                .imports = active->imports};
  size_t imported = active->imports ? active->imports->modules.len : 0;
  MirModuleId owner = imported + 1;
  unit->builds++;
  MirProgram *program = mir_build_program(arena, import, &ctx);
  MirUnit *view = NULL;
  MirUnitStatus status = MIR_UNIT_UNSUPPORTED;
  if (program && !program->had_error &&
      bind_initializers(program, imported, owner)) {
    // Encode the same borrow/consume contract used by the native owner.
    mir_prepare_module(program);
    status = mir_unit_build(program, owner, "module-cache", &view);
  }
  if (status == MIR_UNIT_OK) {
    size_t count = 0;
    for (custom_binops_t *op = unit->module->custom_binops; op; op = op->next) {
      count++;
    }
    const char **names = malloc((count ? count : 1) * sizeof(*names));
    size_t index = 0;
    for (custom_binops_t *op = unit->module->custom_binops; names && op; op = op->next) {
      names[index++] = op->binop;
    }
    status = names ? mir_unit_set_operators(view, names, count) : MIR_UNIT_NO_MEMORY;
    free(names);
  }
  if (status == MIR_UNIT_OK) {
    status = mir_codec_encode(view, &unit->bytes, &unit->size);
  }
  mir_unit_free(view);
  mir_arena_destroy(arena);
  mir_arena_destroy(durable);
  if (status != MIR_UNIT_OK || !decode_unit(unit)) {
    unit->state = LOAD_FAILED;
    return unit_fail(unit, "unsupported module semantics or dependencies");
  }
  publish_type(unit);
  unit->state = LOAD_READY;
  return true;
}

static bool load_import(YLCModule *mod, ModuleLoadStage stage) {
  CacheUnit *unit = find_unit(mod->path);
  if (!unit || active->reason) {
    if (!unit) {
      cache_fail("import outside the validated graph");
    }
    // Stop speculative inference before an undiscovered module can register effects.
    if (stage == MODULE_LOOKUP) {
      mod->type = NULL;
      mod->env = NULL;
      return true;
    }
    return false;
  }
  if (stage == MODULE_CAPTURE) {
    return unit->state == LOAD_SOURCE ? capture(unit) : false;
  }
  if (unit->state == LOAD_READY) {
    return true;
  }
  unsigned char *object = NULL;
  size_t object_size = 0;
  if (module_store_read(unit->key, &unit->bytes, &unit->size, &object, &object_size)) {
    LLVMErrorRef error = mir_object_restore(active->target, object, object_size,
                                            &unit->object);
    free(object);
    if (!llvm_failed(error) && decode_unit(unit)) {
      publish_type(unit);
      unit->state = LOAD_READY;
      unit->hits = 1;
      return true;
    }
    module_store_discard(unit->key);
    mir_object_free(unit->object);
    unit->object = NULL;
    free(unit->bytes);
    unit->bytes = NULL;
    unit->size = 0;
    active->reason = NULL;
  }
  unit->state = LOAD_SOURCE;
  unit->parses++;
  if (active->debug) {
    fprintf(stderr, "module-cache recompile %s reason=missing-or-invalid-bundle\n",
            mod->path);
  }
  return false;
}

static bool compile_owners(void) {
  for (size_t i = 0; i < active->count; i++) {
    CacheUnit *unit = &active->units[i];
    if (unit->native) {
      continue;
    }
    if (mir_native_create(unit->decoded, unit->key, &unit->native) != MIR_UNIT_OK) {
      return cache_fail("owner symbol mapping failed");
    }
    active->mappings[i] = unit->native;
    if (mir_native_graph(unit->native, active->mappings, i + 1) != MIR_UNIT_OK) {
      return cache_fail("missing owner dependency mapping");
    }
    const MirUnitView *view = mir_codec_view(unit->decoded);
    unit->initializer = mir_native_symbol(unit->native,
        (MirUnitRef){.kind = MIR_UNIT_FUNCTION, .module = view->identity,
                      .index = view->initializer});
    if (unit->object) {
      continue;
    }
    char *entry = malloc(strlen(unit->key) + sizeof(OWNER_PREFIX));
    sprintf(entry, "%s%s", OWNER_PREFIX, unit->key);
    unit->natives++;
    bool failed = llvm_failed(mir_object_compile(active->target, unit->native,
                                      MIR_NATIVE_OWNER, entry, &unit->object));
    free(entry);
    if (failed) {
      return unit_fail(unit, "owner compilation failed");
    }
  }
  return true;
}

static bool validate_plugins(const ModuleGraph *graph) {
  return module_graph_valid(graph) ||
         cache_fail("plugin resources changed during compilation");
}

// Session owners are loaded without initialization; import wrappers trigger effects.
void module_cache_begin(LLVMOrcLLJITRef host, LLVMTargetMachineRef machine) {
  if (ylc_config.cache == CACHE_OFF || ylc_config.num_input_scripts > 1 ||
      ylc_config.object_path || ylc_config.test_mode || ylc_config.debug_symbols ||
      ylc_config.dump_ir || ylc_config.dump_ir_pre || ylc_config.dump_mir) {
    return;
  }
  ModuleCache *c = calloc(1, sizeof(*c));
  if (!c) {
    return;
  }
  c->debug = ylc_config.debug_cache;
  c->host = host;
  c->units = calloc(SESSION_MODULE_LIMIT, sizeof(*c->units));
  c->mappings = calloc(SESSION_MODULE_LIMIT, sizeof(*c->mappings));
  c->graphs = calloc(SESSION_MODULE_LIMIT, sizeof(*c->graphs));
  c->session = mir_native_session();
  char *cpu = LLVMGetTargetMachineCPU(machine);
  char *features = LLVMGetTargetMachineFeatureString(machine);
  MirObjectConfig config = {
      .triple = LLVMOrcLLJITGetTripleString(host), .cpu = cpu, .features = features,
      .layout = LLVMOrcLLJITGetDataLayoutStr(host),
      .pipeline = ylc_config.opt_level ? ylc_config.opt_level : YLC_OPT_O3,
      .codegen = LLVMCodeGenLevelDefault, .relocation = LLVMRelocPIC,
      .code_model = LLVMCodeModelDefault};
  active = c;
  bool failed = llvm_failed(mir_object_target(&config, &c->target));
  LLVMDisposeMessage(cpu);
  LLVMDisposeMessage(features);
  if (failed || !c->units || !c->mappings || !c->graphs || !c->session) {
    module_cache_end();
  }
}

static void report_unit(CacheUnit *unit) {
  if (!active->debug) {
    return;
  }
  fprintf(stderr, "module-cache %s %s parse=%u infer=%u mir=%u native=%u decode=%u\n",
          unit->hits ? "hit" : "miss", unit->module->path, unit->parses,
          unit->inferences, unit->builds, unit->natives, unit->decodes);
}

static bool load_live_owners(size_t first) {
  ModuleCache *c = active;
  size_t count = c->count - first;
  const MirObject **objects = calloc(c->count, sizeof(*objects));
  const char **roots = calloc(c->count, sizeof(*roots));
  if (!objects || !roots) {
    free(objects);
    free(roots);
    return cache_fail("owner batch allocation failed");
  }
  for (size_t i = 0; i < c->count; i++) {
    objects[i] = c->units[i].object;
    roots[i] = c->units[i].initializer;
  }
  // Validate the full dependency closure in an unpublished namespace first.
  bool failed = true;
  enum { NATIVE_LOAD_ATTEMPTS = 2 };
  for (unsigned attempt = 0; attempt < NATIVE_LOAD_ATTEMPTS; attempt++) {
    LLVMOrcLLJITRef probe = NULL;
    failed = llvm_failed(mir_object_link(c->target, objects, c->count,
                                         roots, c->count, &probe));
    if (probe) {
      llvm_failed(LLVMOrcDisposeLLJIT(probe));
    }
    if (!failed) {
      failed = llvm_failed(mir_object_extend(c->host, objects + first, count,
                                             roots + first, count));
    }
    if (!failed || attempt + 1 == NATIVE_LOAD_ATTEMPTS) {
      break;
    }
    // Valid typed units can repair corrupt objects without publishing source bindings.
    bool rebuilt = true;
    for (size_t i = first; rebuilt && i < c->count; i++) {
      CacheUnit *unit = &c->units[i];
      module_store_discard(unit->key);
      mir_object_free(unit->object);
      unit->object = NULL;
      unit->hits = 0;
      unit->natives++;
      if (c->debug) {
        fprintf(stderr, "module-cache recompile %s reason=native-load-failed\n",
                unit->module->path);
      }
      char *entry = malloc(strlen(unit->key) + sizeof(OWNER_PREFIX));
      sprintf(entry, "%s%s", OWNER_PREFIX, unit->key);
      rebuilt = !llvm_failed(mir_object_compile(c->target, unit->native,
                                      MIR_NATIVE_OWNER, entry, &unit->object));
      free(entry);
      objects[i] = unit->object;
    }
    if (!rebuilt) {
      break;
    }
  }
  free(objects);
  free(roots);
  if (failed) {
    for (size_t i = first; i < c->count; i++) {
      module_store_discard(c->units[i].key);
    }
    return cache_fail("native load failed; source retry");
  }
  for (size_t i = first; i < c->count; i++) {
    CacheUnit *unit = &c->units[i];
    LLVMOrcExecutorAddress init = 0;
    if (llvm_failed(LLVMOrcLLJITLookup(c->host, &init, unit->initializer)) ||
        mir_native_register(c->session, unit->initializer,
          (void (*)(void))(uintptr_t)init, NULL, 0) != MIR_UNIT_OK) {
      return cache_fail("initializer registration failed");
    }
    if (!unit->hits) {
      size_t size;
      const void *object = mir_object_bytes(unit->object, &size);
      ModuleStoreWrite stored = module_store_write(unit->key, unit->bytes,
                                                    unit->size, object, size);
      if (c->debug) {
        fprintf(stderr, "module-cache %s %s\n",
                stored == MODULE_STORE_STORED ? "stored" :
                stored == MODULE_STORE_RETAINED ? "retained" : "bypass storage",
                unit->module->path);
      }
    }
  }
  return true;
}

static void refresh_types(TypeEnv **env, MirStackFrame *frame) {
  ModuleCache *c = active;
  // Substitution copies module entries; reuse this session's decoded schemes.
  for (size_t i = 0; i < c->count; i++) {
    publish_type(&c->units[i]);
  }
  TypeEnv **tail = env;
  for (TypeEnv *old = *env; old; old = old->next) {
    TypeEnv *copy = t_alloc(sizeof(*copy));
    *copy = *old;
    MirSymbol *symbol = ht_get(frame->table, old->name);
    CacheUnit *unit = symbol ? find_unit(symbol->module_path) : NULL;
    if (unit && symbol->module_member_name) {
      for (TypeEnv *e = unit->module->env; e; e = e->next) {
        if (!strcmp(e->name, symbol->module_member_name)) {
          copy->type = e->type;
          copy->scheme_vars = e->scheme_vars;
          copy->predicates = e->predicates;
          break;
        }
      }
    } else if (unit && symbol->kind == MIR_SYMBOL_MODULE) {
      copy->type = unit->module->type;
    }
    *tail = copy;
    tail = &copy->next;
  }
  *tail = NULL;
}

MirProgram *module_cache_prepare(const Ast *entry, TypeEnv **env,
                                 MirStackFrame *frame) {
  ModuleCache *c = active;
  if (!c) {
    return NULL;
  }
  c->reason = NULL;
  bool pending = false;
  hti registered = ht_iterator(&module_registry);
  while (ht_next(&registered)) {
    YLCModule *module = registered.value;
    if (!module->env && !find_unit(module->path)) {
      pending = true;
      break;
    }
  }
  // Loaded owners reuse session schemes without decoding or filesystem I/O.
  if (!pending) {
    if (c->count) {
      refresh_types(env, frame);
    }
    return c->imports;
  }
  const char *settings = mir_object_settings(c->target);
  char *identity = malloc(strlen(settings) + sizeof("/rc=1"));
  sprintf(identity, "%s/rc=%u", settings, ylc_config.perceus_rc);
  ModuleGraph *graph = module_graph_create(entry, identity, &c->reason);
  free(identity);
  size_t first = c->count;
  MirProgram *prefix = c->imports;
  YLCModule saved[SESSION_MODULE_LIMIT];
  bool eligible = graph != NULL;
  for (size_t i = 0; eligible && i < module_graph_count(graph); i++) {
    YLCModule *module = module_graph_at(graph, i);
    CacheUnit *loaded = find_unit(module->path);
    if (loaded) {
      if (strcmp(loaded->key, module_graph_key(graph, i))) {
        eligible = cache_fail("loaded module revision changed");
        break;
      }
      continue;
    }
    // Never replace initialized source storage with a later cached owner.
    if (module->env) {
      eligible = cache_fail("source module already active");
      break;
    }
    if (c->count == SESSION_MODULE_LIMIT) {
      eligible = false;
      break;
    }
    saved[c->count - first] = *module;
    c->units[c->count++] = (CacheUnit){.module = module,
        .key = module_graph_key(graph, i)};
  }
  module_set_loader(load_import);
  for (size_t i = first; eligible && i < c->count; i++) {
    init_import(c->units[i].module);
    eligible = c->units[i].state == LOAD_READY;
  }
  eligible = eligible && compile_owners() && validate_plugins(graph);
  module_set_loader(NULL);
  if (eligible && c->count > first) {
    eligible = load_live_owners(first);
  }
  if (!eligible) {
    if (c->debug && ht_length(&module_registry)) {
      fprintf(stderr, "module-cache bypass: %s\n",
              c->reason ? c->reason : "unsupported import graph");
    }
    for (size_t i = first; i < c->count; i++) {
      CacheUnit *unit = &c->units[i];
      *unit->module = saved[i - first];
      mir_native_free(unit->native);
      mir_object_free(unit->object);
      free(unit->bytes);
      memset(unit, 0, sizeof(*unit));
    }
    c->count = first;
    c->imports = prefix;
    module_graph_free(graph);
  } else {
    c->graphs[c->graph_count++] = graph;
  }
  if (c->count) {
    refresh_types(env, frame);
  }
  if (eligible) {
    for (size_t i = first; i < c->count; i++) {
      report_unit(&c->units[i]);
    }
  }
  return c->imports;
}

bool module_cache_lower(MirProgram *program, LLVMModuleRef module,
                        LLVMBuilderRef builder, const char *entry) {
  ModuleCache *c = active;
  if (!c || !c->count) {
    return false;
  }
  if (!bind_initializers(program, c->imports->modules.len, program->root_module)) {
    return false;
  }
  for (size_t i = 0; i < c->count; i++) {
    if (mir_native_bind(c->units[i].native, program) != MIR_UNIT_OK) {
      return false;
    }
  }
  MirNative *native = c->units[c->count - 1].native;
  if (mir_native_graph(native, c->mappings, c->count) != MIR_UNIT_OK) {
    return false;
  }
  // The host calls every submission with a void ABI; the MIR already prints values.
  for (size_t i = 0; i < program->functions.len; i++) {
    MirFunction *fn = program->functions.items[i];
    if (strcmp(fn->name, "$top")) {
      continue;
    }
    fn->type = &t_void;
    for (size_t bi = 0; bi < fn->blocks.len; bi++) {
      MirTerminator *term = &fn->blocks.items[bi]->term;
      if (term->kind == MIR_TERM_RETURN) {
        term->value = MIR_NO_VALUE;
      }
    }
  }
  bool ready = mir_native_lower(native, MIR_NATIVE_IMPORT, module, builder,
                                entry) == MIR_UNIT_OK;
  MirArena **callers = realloc(c->callers,
      (c->caller_count + 1) * sizeof(*callers));
  if (!callers) {
    return cache_fail("caller retention allocation failed");
  }
  c->callers = callers;
  c->callers[c->caller_count++] = program->arena;
  return ready;
}

void module_cache_end(void) {
  ModuleCache *c = active;
  if (!c) {
    return;
  }
  module_set_loader(NULL);
  for (size_t i = 0; i < c->count; i++) {
    mir_native_free(c->units[i].native);
    mir_object_free(c->units[i].object);
    free(c->units[i].bytes);
  }
  for (size_t i = 0; i < c->arena_count; i++) {
    mir_codec_free(c->arenas[i]);
  }
  for (size_t i = 0; i < c->caller_count; i++) {
    mir_arena_destroy(c->callers[i]);
  }
  for (size_t i = 0; i < c->graph_count; i++) {
    module_graph_free(c->graphs[i]);
  }
  mir_native_session_free(c->session);
  mir_object_target_free(c->target);
  free(c->graphs);
  free(c->callers);
  free(c->units);
  free(c->mappings);
  free(c->arenas);
  free(c);
  active = NULL;
}
