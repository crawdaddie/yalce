#include "./audio_jit.h"
#include "../../lang/backend_llvm/lib_registry.h"
#include "../../lang/config.h"
#include "../../lang/types/builtins.h"
#include "../../lang/types/inference.h"
#include "../../lang/types/type_ser.h"
#include "../../lang/ylc_datatypes.h"
#include "../engine/common.h"
#include "../engine/ctx.h"
#include "../engine/node.h"
#include "./osc_kernels.h"
#include "mir/mir.h"
#include "mir/mir_extension.h"
#include "serde.h"

#include <dlfcn.h>
#include <limits.h>
#include <math.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

/* ============================================================================
 * Audio JIT lowering pipeline
 * ----------------------------------------------------------------------------
 * A user `@Audio fn` (e.g. `s = @Audio fn () -> sin_osc 440.`) is compiled into
 * a self-contained "synth bundle": a set of MIR functions that the main
 * `lower_mir` lowers to LLVM together with the rest of the program. At runtime
 * the engine renders each synth over a frame range. Hosts may still call
 * its frame adapter directly.
 *
 * The pipeline, source-to-sound:
 *
 *   1. Library load (`ylc_audio_jit_init`, file-scope constructor):
 *      - Registers the precompiled kernel bitcode `osc_kernels.bc` with the MIR
 *        program and JIT module so C kernel symbols like
 *        `ylc_audio_sin_osc_kernel` are available for linking.
 *      - Registers the `Audio` builtin handler (`MirCompileAudioHandler`) and
 *        per-osc node builtins. Audio builtins are described in the
 *        `audio_builtins[]` table below.
 *
 *   2. Synth construction (`audio_mir_build_synth_functions`): for each
 *      `@Audio fn` it builds five MIR functions in the shared program:
 *        cons (ctor)   - allocates the engine Node + state, wires child inputs
 *        init          - zeroes/initialises per-node state
 *        kernel        - the per-sample computation (where builtin kernels are
 *                        called); built with `audio->kernel_builder`
 *        frame_fn      - the engine `frame_perform` entry: reads inputs for
 *                        the frame, calls `kernel_fn`, writes the sample(s) to
 *                        the output buffer.
 *        block_fn      - specializes the block loop with this frame function.
 *
 *   3. Builtin call lowering (e.g. `sin_osc freq`): the builtin's `emit` hook
 *      (`audio_builtin_emit_num_state` for oscillators) normalises the args
 *      (lane expansion, see below) and calls the central builder
 *      `audio_mir_emit_kernel_call_lanes`. That builder:
 *        - Creates an extern ref to the C kernel symbol
 *          (`audio_mir_extern_ref` -> `mir_program_add_extern_function`),
 *          which links against the `osc_kernels.bc` bitcode at JIT time. The
 *          kernel itself is a single precompiled, `always_inline` C function
 *          (`ylc_audio_sin_osc_kernel` in osc_kernels.c); its DSP is NOT
 *          recompiled per use -- only the glue is generated here.
 *        - Reserves a slice of the synth's state block
 *          (`audio_mir_reserve_state_slot` + `audio_mir_state_slot_ptr`) sized
 *          by the builtin's `state_size`/`state_align` (e.g.
 * `sizeof(SinOscState)` = the oscillator phase). All per-instance oscillator
 * state lives in one contiguous block per Node, addressed by offset.
 *        - Emits a `mir_call_value` to the kernel extern with
 *          `[state_ptr, spf, freq]`, producing a `double` sample.
 *
 *   4. Ctor -> engine wiring (`audio_mir_emit_constructor`): the ctor function
 *      calls the runtime `ylc_create_audio_frame_node(frame_fn, num_inputs,
 *      output_lanes, state_bytes, name)` to allocate the engine `Node` (setting
 *      `node->frame_perform = frame_fn` and reserving `state_bytes`), then
 *      `ylc_audio_node_inline_state(node)` to get the state buffer, calls the
 *      synth `init_fn(state)`, and `node_connect_input(i, node, child)` for
 *      each input node to wire the graph.
 *
 *   5. Lowering + linking: all synth MIR functions live in the same
 *      `mir_program` as the user code, so `lower_mir` lowers them together. The
 *      extern kernel symbols are resolved at JIT link time from
 * `osc_kernels.bc`. The kernel's `always_inline` attribute lets LLVM inline the
 * DSP body straight into `kernel_fn`/`frame_fn`, so per-frame `sin_osc` becomes
 *      straight-line table-lookup code with no call overhead.
 *
 *   6. The engine dispatches one block per active node. Nested synths still
 *      compose through sample kernels with independent state.
 * ============================================================================
 */

void *ylc_get_output_buf(void *node_raw) {
  return ((Node *)node_raw)->output.buf;
}

void *ylc_audio_node_inline_state(void *node_raw) {
  return node_state(node_raw);
}

void ylc_audio_memzero(void *ptr, int32_t size) {
  if (ptr && size > 0) {
    memset(ptr, 0, (size_t)size);
  }
}

void ylc_audio_node_set_state_init(void *node_raw, void *init_raw) {
  Node *node = (Node *)node_raw;
  if (!node) {
    return;
  }

#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wpedantic"
#endif
  node->state_init = (node_state_init_func_t)init_raw;
#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif
}

static size_t ylc_audio_align_size(size_t value, size_t alignment) {
  if (alignment == 0) {
    return value;
  }
  const size_t mask = alignment - 1;
  return (value + mask) & ~mask;
}

extern double ylc_read_inlet_node(void *node_raw, int64_t frame);
double ylc_read_inlet_node_i32(void *node_raw, int frame) {
  return ylc_read_inlet_node(node_raw, (int64_t)frame);
}

/* Older compiled constructors still reference this symbol. */
void ylc_audio_node_set_worker_safe(void *node_raw, int safe) {
  Node *node = node_raw;
  if (node) {
    node->worker_safe = safe != 0;
  }
}

Node *ylc_create_audio_frame_node(frame_perform_func_t frame_perform,
                                  int num_inputs, int output_layout,
                                  int state_bytes, const char *meta_name) {
  size_t aligned_state_bytes = ylc_audio_align_size(
      state_bytes > 0 ? (size_t)state_bytes : 0, __alignof__(double));
  size_t total = sizeof(Node) + aligned_state_bytes +
                 ((size_t)BUF_SIZE * (size_t)output_layout * sizeof(double));

  const ylc_node_allocator_t *allocator = ylc_node_allocator_get();
  Node *node;
  if (allocator && allocator->alloc) {
    node = (Node *)allocator->alloc(total, allocator->user_data);
  } else {
    node = (Node *)calloc(1, total);
  }
  if (!node) {
    return NULL;
  }

  // @Audio helpers and callbacks may mutate only instance-owned state.
  node->worker_safe = true;
  node->frame_perform = frame_perform;
  node->block_perform = NULL;
  node->num_inputs = num_inputs;
  node->state_size = (int)aligned_state_bytes;
  node->buffer_param_mask = 0;
  node->state_ptr =
      aligned_state_bytes ? (void *)((char *)node + sizeof(Node)) : NULL;
  node->meta = (char *)meta_name;
  node->output = (Signal){
      .layout = output_layout,
      .size = BUF_SIZE,
      .buf = (double *)((char *)node + sizeof(Node) + aligned_state_bytes),
  };
  node->next = NULL;

  return node;
}

#define PMAP_SEPARATOR '\x1f'

/* Name -> ctor-input-index lookup over a separator-delimited name table. */
int ylc_pmap_lookup(const char *joined_names, int count, _String name) {
  if (!joined_names || !name.chars || name.size < 0) {
    return -1;
  }

  const char *entry = joined_names;
  for (int i = 0; i < count; i++) {
    const char *separator = strchr(entry, PMAP_SEPARATOR);
    size_t len = separator ? (size_t)(separator - entry) : strlen(entry);
    if ((int32_t)len == name.size &&
        memcmp(entry, name.chars + name.offset, (size_t)name.size) == 0) {
      return i;
    }
    if (!separator) {
      break;
    }
    entry = separator + 1;
  }
  return -1;
}

int ylc_input_index(Node *node, _String name) {
  const char *map = node && node->meta ? strchr(node->meta, PMAP_SEPARATOR) : NULL;
  return map ? ylc_pmap_lookup(map + 1, node->num_inputs, name) : -1;
}

#ifndef YLC_AUDIO_RUNTIME_ONLY
#define MIR_AUDIO_CONTEXT_KIND "Audio"

static const char SF_PLAY2[] = "sf_play2";
static const char SF_PLAY_LOOP_XFADE2[] = "sf_play_loop_xfade2";
static const char SF_PLAY_LOOP2[] = "sf_play_loop2";
static const char SF_PLAY_LOOP[] = "sf_play_loop";

/* SF owns the alias; only audio lowering assigns it resource semantics. */
static bool is_buffer_ref(Type *type) {
  return type && is_pointer_type(type) && type->alias &&
         strcmp(type->alias, "BufferRef") == 0;
}

typedef enum {
  AUDIO_PARAM_SIGNAL,
  AUDIO_PARAM_BUFFER,
} AudioParamKind;

typedef struct {
  AudioParamKind kind;
  int input_index;
  size_t state_offset;
} AudioParam;

typedef struct MirAudioSynthBuildCtx {
  MirProgram *program;
  MirArena *arena;
  Ast *app;
  Ast *lambda;
  MirCtx *parent_ctx;
  const char *name;
  int num_inputs; /* Source arity, including resources. */
  int signal_count;
  int output_lanes;
  AudioParam *params;
  const char **param_names;
  Ast **capture_asts;
  size_t capture_count;
  int state_bytes;

  MirFunction *ctor_fn;
  MirFunction *init_fn;
  MirFunction *kernel_fn;
  MirFunction *frame_fn;
  MirFunction *block_fn;

  MirBuilder ctor_builder;
  MirBuilder init_builder;
  MirBuilder kernel_builder;
  MirBuilder frame_builder;
} MirAudioSynthBuildCtx;

enum { AUDIO_BUNDLE_FUNCTIONS = 5 };

typedef enum AudioSynthScope {
  AUDIO_SYNTH_EXPORTED,
  AUDIO_SYNTH_LOCAL,
} AudioSynthScope;

typedef struct {
  uint64_t id;
  const char **param_names;
  int count;
} MirAudioSynthMetadata;

typedef struct MirAudioSynthSymbol {
  const char *name;
  AudioSynthScope scope;
  MirAudioSynthMetadata metadata;
  int num_inputs; /* Source arity, including resources. */
  int signal_count;
  int output_lanes;
  AudioParam *params;
  const char **param_names; /* Ctor param names, num_inputs entries. */
  Ast **capture_asts;
  size_t capture_count;
  int state_bytes;
  MirFunction *ctor_fn;
  MirFunction *init_fn;
  MirFunction *kernel_fn;
  MirFunction *frame_fn;
  MirFunction *block_fn;
} MirAudioSynthSymbol;

static uint64_t next_synth_metadata_id = 1;

static MirValueId
audio_mir_call_synth_in_audio_context(MirBuilder *builder, Ast *app,
                                      MirCtx *ctx, MirAudioSynthSymbol *synth);
static MirValueId MirAudioSynthSymbolHandler(MirBuilder *builder, Ast *app,
                                             MirCtx *ctx, MirSymbol *symbol);

typedef struct AudioValue AudioValue;

typedef enum AudioValueKind {
  AUDIO_VALUE_NONE,
  AUDIO_VALUE_MIR,
  AUDIO_VALUE_SYNTH,
  AUDIO_VALUE_PARTIAL_SYNTH,
  AUDIO_VALUE_PARTIAL_BUILTIN,
} AudioValueKind;

typedef struct AudioPartialBuiltin {
  const char *name;
  Type *type;
  size_t argc;
  AudioValue *args;
} AudioPartialBuiltin;

typedef struct AudioPartialSynth {
  MirAudioSynthSymbol *synth;
  Type *type;
  size_t argc;
  AudioValue *args;
} AudioPartialSynth;

struct AudioValue {
  AudioValueKind kind;
  Type *type;
  MirValueId value;
  int lanes;
  MirValueId *vec;
  MirAudioSynthSymbol *synth;
  AudioPartialSynth *partial_synth;
  AudioPartialBuiltin *partial;
};

typedef struct AudioStateSlot {
  size_t offset;
  size_t size;
  size_t align;
  Type *type;
  const char *name;
  bool zero_bytes;
  struct AudioStateSlot *next;
} AudioStateSlot;

typedef struct AudioStateInitStore {
  size_t offset;
  Type *type;
  Ast *expr;
  struct AudioStateInitStore *next;
} AudioStateInitStore;

typedef struct AudioInitCall {
  MirFunction *init_fn;
  size_t state_offset;
  Type *state_type;
  const char *name;
  struct AudioInitCall *next;
} AudioInitCall;

typedef struct AudioFnRefCache {
  MirFunction *owner;
  MirBlock *block;
  MirFunction *target;
  Type *type;
  MirValueId value;
  struct AudioFnRefCache *next;
} AudioFnRefCache;

typedef struct AudioLocalBinding {
  const char *name;
  AudioValue value;
  /* If the bound value is an array with a compile-time-known size (array
     literal, array_fill_const, etc.), the number of elements. Zero means the
     size is unknown or the binding is not a fixed-size array. */
  int array_size;
  struct AudioLocalBinding *next;
} AudioLocalBinding;

typedef struct AudioCompileCtx {
  MirAudioSynthBuildCtx *bundle;
  MirProgram *program;
  MirArena *arena;
  Ast *app;
  Ast *lambda;
  MirCtx *parent_ctx;
  MirCtx *mir_ctx;

  MirBuilder *cons_builder;
  MirBuilder *init_builder;
  MirBuilder *kernel_builder;
  MirBuilder *frame_builder;

  MirFunction *cons_fn;
  MirFunction *init_fn;
  MirFunction *kernel_fn;
  MirFunction *frame_fn;
  MirFunction *bundle_fns[AUDIO_BUNDLE_FUNCTIONS];
  size_t bundle_fns_len;

  Type *ptr_char_type;
  Type *ptr_double_type;
  Type *ptr_ptr_type;

  MirValueId node_param;
  MirValueId state_param;
  MirValueId frame_param;
  MirValueId spf_param;
  MirValueId inputs_param;

  size_t state_cursor;
  AudioStateSlot *state_slots;
  AudioStateInitStore *state_inits;
  AudioInitCall *init_calls;
  AudioFnRefCache *fn_refs;
  AudioLocalBinding *locals;
} AudioCompileCtx;

static AudioValue audio_mir_apply_audio_value(AudioCompileCtx *audio,
                                              Ast *origin, AudioValue callable,
                                              AudioValue *args,
                                              size_t arg_count,
                                              const char *instance_prefix);
static AudioValue audio_mir_emit_audio_hof(AudioCompileCtx *audio, Ast *app,
                                           const char *name);
static AudioValue audio_mir_callable_from_ast(AudioCompileCtx *audio, Ast *ast,
                                              const char *prefix);

static AudioValue audio_mir_delay_line(AudioCompileCtx *audio, Ast *app);
static bool audio_mir_value_const_double(AudioCompileCtx *audio,
                                         MirValueId value, double *out_value);
static Type *audio_mir_tuple_type(AudioCompileCtx *audio, Type *preferred,
                                  Type *lane_type, int lanes);

static bool audio_mir_stereo_param(Ast *lambda, size_t index) {
  if (!lambda || lambda->tag != AST_LAMBDA) {
    return false;
  }

  AstList *annotation = lambda->data.AST_LAMBDA.type_annotations;
  for (size_t i = 0; i < index && annotation; i++) {
    annotation = annotation->next;
  }

  Ast *ast = annotation ? annotation->ast : NULL;
  return ast && ast->tag == AST_IDENTIFIER && ast->data.AST_IDENTIFIER.value &&
         strcmp(ast->data.AST_IDENTIFIER.value, "Stereo") == 0;
}

static Type *audio_mir_stereo_type(MirArena *arena) {
  if (!arena) {
    return NULL;
  }

  Type **items =
      mir_arena_alloc(arena, sizeof(Type *) * 2, __alignof__(Type *));
  Type *type = mir_arena_alloc(arena, sizeof(Type), __alignof__(Type));
  if (!items || !type) {
    return NULL;
  }

  items[0] = &t_num;
  items[1] = &t_num;
  memset(type, 0, sizeof(*type));
  type->kind = T_CONS;
  type->data.T_CONS.name = TYPE_NAME_TUPLE;
  type->data.T_CONS.args = items;
  type->data.T_CONS.num_args = 2;
  return type;
}

typedef struct AudioBundleOptCtx {
  MirProgram *program;
  MirArena *arena;
  MirFunction *cons_fn;
  MirFunction *init_fn;
  MirFunction *kernel_fn;
  MirFunction *frame_fn;
  MirFunction **fns;
  size_t fns_len;
} AudioBundleOptCtx;

typedef struct AudioMirKernelArgLanes {
  Type *type;
  MirValueId *values;
} AudioMirKernelArgLanes;

typedef struct AudioBuiltin AudioBuiltin;
typedef AudioValue (*AudioBuiltinEmitFn)(const AudioBuiltin *builtin,
                                         AudioCompileCtx *audio, Ast *origin,
                                         AudioValue *args, size_t argc);

/* Describes one audio builtin (e.g. sin_osc). The compiler dispatches a call to
   `name` to `emit`, which builds the MIR glue that calls the precompiled C
   `kernel_symbol`. `state_size`/`state_align` reserve a slice of the synth's
   per-node state block (e.g. the oscillator phase); `state_name` labels it for
   debugging. See the file header for the full lowering pipeline. */
struct AudioBuiltin {
  const char *name;
  /* Number of source-level arguments the builtin expects (its arity). Fewer
     applied args => partial application / currying (see audio_mir_*_partial_*),
     more than this is an error. */
  size_t source_argc;
  const char *kernel_symbol;
  AudioBuiltinEmitFn emit;
  size_t state_size;
  size_t state_align;
  const char *state_name;
  /* Lane expansion mask: bits set for arguments that drive multi-channel
     expansion. If an argument in the mask has more lanes (channels) than the
     current lane count, the call expands to that many lanes, broadcasting the
     non-masked (scalar) arguments across all lanes. See
     audio_mir_normalize_num_kernel_args_masked. */
  uint64_t lane_expand_mask;
  /* Optional argument reordering: maps kernel-arg index -> source-arg index.
     Used by builtins whose call-site argument order differs from the C kernel
     signature (e.g. pm_osc). NULL means identity order. */
  const size_t *arg_order;
  /* Number of arguments actually passed to the C kernel. When 0, defaults to
     the call's argc; otherwise lets the kernel take fewer args than the call
     (the rest are handled by the synth glue, e.g. state/spf injected by the
     emitter). */
  size_t kernel_argc;
};

/* Bit i of a lane-expand mask selects argument i for multi-channel expansion.
 */
#define AUDIO_ARG_MASK(index) (UINT64_C(1) << (index))
#define AUDIO_ARG_MASK_ALL(argc)                                               \
  ((argc) >= 64 ? UINT64_MAX : ((UINT64_C(1) << (argc)) - UINT64_C(1)))

static uint64_t audio_arg_mask(size_t index) {
  return index < 64 ? (UINT64_C(1) << index) : 0;
}

static MirValueId MirCompileAudioNodeBuiltinHandler(MirBuilder *builder,
                                                    Ast *app, MirCtx *ctx,
                                                    MirBuiltinSymbol *symbol);

#define AUDIO_VALUE_NULL                                                       \
  (AudioValue) {                                                               \
    .kind = AUDIO_VALUE_NONE, .type = NULL, .value = MIR_NO_VALUE, .lanes = 0, \
    .vec = NULL, .synth = NULL, .partial_synth = NULL, .partial = NULL         \
  }

static MirArena *audio_mir_bundle_arena(MirBuilder *builder) {
  if (!builder || !builder->program) {
    return NULL;
  }
  return builder->program->durable_arena ? builder->program->durable_arena
                                         : builder->program->arena;
}

static Type *audio_mir_fn_type(MirArena *arena, Type **params,
                               size_t params_len, Type *ret) {
  if (!arena || !ret || (params_len && !params)) {
    return NULL;
  }
  if (params_len == 0) {
    Type *fn = mir_arena_alloc(arena, sizeof(Type), __alignof__(Type));
    if (!fn) {
      return NULL;
    }
    memset(fn, 0, sizeof(*fn));
    fn->kind = T_FN;
    fn->data.T_FN.from = &t_void;
    fn->data.T_FN.to = ret;
    return fn;
  }

  Type *type = ret;
  for (size_t i = params_len; i > 0; i--) {
    Type *fn = mir_arena_alloc(arena, sizeof(Type), __alignof__(Type));
    if (!fn) {
      return NULL;
    }
    memset(fn, 0, sizeof(*fn));
    fn->kind = T_FN;
    fn->data.T_FN.from = params[i - 1];
    fn->data.T_FN.to = type;
    type = fn;
  }
  return type;
}

static Type *audio_mir_ptr_to(MirArena *arena, Type *pointee) {
  if (!arena || !pointee) {
    return &t_ptr;
  }

  Type **args = mir_arena_alloc(arena, sizeof(Type *), __alignof__(Type *));
  Type *type = mir_arena_alloc(arena, sizeof(Type), __alignof__(Type));
  if (!args || !type) {
    return &t_ptr;
  }
  args[0] = pointee;
  memset(type, 0, sizeof(*type));
  type->kind = T_CONS;
  type->data.T_CONS.name = TYPE_NAME_PTR;
  type->data.T_CONS.args = args;
  type->data.T_CONS.num_args = 1;
  type->alias = TYPE_NAME_PTR;
  return type;
}

static size_t audio_mir_align_up(size_t value, size_t align) {
  if (align == 0) {
    return value;
  }
  return (value + align - 1) & ~(align - 1);
}

static int audio_mir_align_up_i(int value, int align) {
  if (align <= 1) {
    return value;
  }
  return (value + align - 1) & ~(align - 1);
}

static int audio_mir_alignof_type(Type *type) {
  if (!type) {
    return (int)sizeof(void *);
  }
  switch (type->kind) {
  case T_BOOL:
  case T_CHAR:
    return 1;
  case T_INT:
    return 4;
  case T_NUM:
  case T_UINT64:
    return 8;
  case T_CONS: {
    if (is_tuple_type(type)) {
      int align = 1;
      for (int i = 0; i < type->data.T_CONS.num_args; i++) {
        int a = audio_mir_alignof_type(type->data.T_CONS.args[i]);
        if (a > align) {
          align = a;
        }
      }
      return align;
    }
    if (is_array_type(type)) {
      return sizeof(void *);
    }
    return (int)sizeof(void *);
  }
  default:
    return (int)sizeof(void *);
  }
}

static int audio_mir_sizeof_type(Type *type) {
  if (!type) {
    return (int)sizeof(void *);
  }
  switch (type->kind) {
  case T_BOOL:
  case T_CHAR:
    return 1;
  case T_INT:
    return 4;
  case T_NUM:
  case T_UINT64:
    return 8;
  case T_CONS: {
    if (is_tuple_type(type)) {
      int offset = 0;
      int align = 1;
      for (int i = 0; i < type->data.T_CONS.num_args; i++) {
        Type *field = type->data.T_CONS.args[i];
        int field_align = audio_mir_alignof_type(field);
        if (field_align > align) {
          align = field_align;
        }
        offset = audio_mir_align_up_i(offset, field_align);
        offset += audio_mir_sizeof_type(field);
      }
      return audio_mir_align_up_i(offset, align);
    }
    if (is_array_type(type)) {
      return 4 + 4 + (int)sizeof(void *);
    }
    return (int)sizeof(void *);
  }
  default:
    return (int)sizeof(void *);
  }
}

MirFunction *mir_program_add_extern_function_arena(MirProgram *program,
                                                   const char *name, Type *type,
                                                   Ast *origin,
                                                   MirArena *alloc_arena);

static MirFunction *audio_mir_extern_fn(MirBuilder *builder, const char *name,
                                        Type *type, Ast *origin) {
  if (!builder || !builder->program || !name || !type) {
    return NULL;
  }

  MirArena *arena = audio_mir_bundle_arena(builder);
  Type *fn_type =
      arena == builder->program->durable_arena ? deep_copy_type(type) : type;
  return mir_program_add_extern_function_arena(builder->program, name, fn_type,
                                               origin, arena);
}

static MirValueId audio_mir_extern_ref(MirBuilder *builder, const char *name,
                                       Type *type, Ast *origin) {
  MirFunction *fn = audio_mir_extern_fn(builder, name, type, origin);
  return fn ? mir_fn_ref(builder, type, origin, fn) : MIR_NO_VALUE;
}

static void audio_set_callbacks(MirBuilder *builder, MirArena *arena,
                                Ast *origin, MirValueId node,
                                MirFunction *init_fn, MirFunction *block_fn) {
  if (!builder || !arena || node == MIR_NO_VALUE || !init_fn || !block_fn) {
    return;
  }

  Type *set_params[] = {&t_ptr, &t_ptr, &t_ptr};
  Type *set_type = audio_mir_fn_type(
      arena, set_params, sizeof(set_params) / sizeof(set_params[0]), &t_void);
  MirValueId set_ref = audio_mir_extern_ref(builder, "ylc_audio_set_callbacks",
                                            set_type, origin);
  MirValueId init_ref = mir_fn_ref(builder, init_fn->type, origin, init_fn);
  MirValueId block_ref = mir_fn_ref(builder, block_fn->type, origin, block_fn);
  mir_call_value(builder, &t_void, origin, set_ref, set_type,
                 (MirValueId[]){node, init_ref, block_ref}, 3);
}

static MirValueId audio_mir_fn_ref(AudioCompileCtx *audio, MirBuilder *builder,
                                   Type *type, Ast *origin, MirFunction *fn) {
  if (!builder || !fn) {
    return MIR_NO_VALUE;
  }

  Type *ref_type = type ? type : fn->type;
  if (!audio || !audio->arena || !builder->fn || !builder->block) {
    return mir_fn_ref(builder, ref_type, origin, fn);
  }

  for (AudioFnRefCache *ref = audio->fn_refs; ref; ref = ref->next) {
    if (ref->owner == builder->fn && ref->block == builder->block &&
        ref->target == fn &&
        (ref->type == ref_type || types_equal(ref->type, ref_type))) {
      return ref->value;
    }
  }

  MirValueId value = mir_fn_ref(builder, ref_type, origin, fn);
  if (value == MIR_NO_VALUE) {
    return MIR_NO_VALUE;
  }

  AudioFnRefCache *ref = mir_arena_alloc(audio->arena, sizeof(AudioFnRefCache),
                                         __alignof__(AudioFnRefCache));
  if (!ref) {
    return value;
  }
  *ref = (AudioFnRefCache){
      .owner = builder->fn,
      .block = builder->block,
      .target = fn,
      .type = ref_type,
      .value = value,
      .next = audio->fn_refs,
  };
  audio->fn_refs = ref;
  return value;
}

static bool audio_mir_add_params(MirFunction *fn, Type **params,
                                 const char **names, Ast **origins,
                                 size_t params_len, Ast *origin) {
  if (!fn || (params_len && !params)) {
    return false;
  }
  for (size_t i = 0; i < params_len; i++) {
    const char *name =
        names && names[i] ? names[i] : mir_arena_printf(fn->arena, "arg%zu", i);
    Ast *param_origin = origins && origins[i] ? origins[i] : origin;
    if (mir_function_add_param(fn, name ? name : "arg", params[i],
                               param_origin) == MIR_NO_VALUE) {
      return false;
    }
  }
  return true;
}

static AudioValue audio_mir_expr(AudioCompileCtx *audio, Ast *ast);
static AudioValue
audio_mir_emit_synth_in_audio_context(AudioCompileCtx *audio, Ast *app,
                                      MirAudioSynthSymbol *synth);
static void audio_mir_emit_local_synth_stubs(MirAudioSynthBuildCtx *ctx);

static MirFunction *audio_mir_build_bundle_fn(MirAudioSynthBuildCtx *ctx,
                                              const char *suffix, Type *type,
                                              Type **params, const char **names,
                                              Ast **origins, size_t params_len,
                                              MirBuilder *out_builder) {
  if (!ctx || !ctx->program || !suffix || !type || !out_builder) {
    return NULL;
  }

  const char *name =
      mir_arena_printf(ctx->program->arena, "%s.%s",
                       ctx->name ? ctx->name : "audio_synth", suffix);
  MirFunction *fn = mir_program_add_function_arena(
      ctx->program, name, type, ctx->app,
      ctx->arena ? ctx->arena : ctx->program->arena);
  if (fn) {
    fn->metadata.skip_rc_markers = true;
  }
  if (!fn ||
      !audio_mir_add_params(fn, params, names, origins, params_len, ctx->app)) {
    return NULL;
  }

  MirBlock *entry = mir_function_add_block(fn, "entry");
  if (!entry) {
    return NULL;
  }

  mir_builder_init(out_builder, ctx->program, fn);
  mir_builder_position_at_end(out_builder, entry);

  return fn;
}

static MirFunction *audio_mir_build_frame_fn(MirAudioSynthBuildCtx *ctx) {
  if (!ctx || !ctx->program || !ctx->program->arena) {
    return NULL;
  }

  MirArena *arena = ctx->arena ? ctx->arena : ctx->program->arena;
  Type *ptr_char = audio_mir_ptr_to(arena, &t_char);
  Type *ptr_ptr = audio_mir_ptr_to(arena, &t_ptr);
  Type *params[] = {&t_ptr, ptr_char, ptr_ptr, &t_int, &t_num};
  const char *names[] = {"node", "state", "inputs", "frame", "spf"};
  size_t params_len = sizeof(params) / sizeof(params[0]);
  Type *type = audio_mir_fn_type(arena, params, params_len, &t_void);
  return audio_mir_build_bundle_fn(ctx, "frame", type, params, names, NULL,
                                   params_len, &ctx->frame_builder);
}

static MirFunction *audio_build_block_fn(MirAudioSynthBuildCtx *ctx) {
  MirFunction *frame = ctx->frame_fn;
  if (!frame) {
    return NULL;
  }
  MirArena *arena = frame->arena;
  Type *params[] = {&t_ptr, &t_ptr, &t_ptr, &t_int, &t_int, &t_num};
  const char *names[] = {"node", "state", "inputs", "begin", "end", "spf"};
  const size_t count = sizeof(params) / sizeof(params[0]);
  Type *type = audio_mir_fn_type(arena, params, count, &t_void);
  MirBuilder b;
  MirFunction *block = audio_mir_build_bundle_fn(ctx, "block", type, params,
                                                 names, NULL, count, &b);
  if (!block) {
    return NULL;
  }

  Type *loop_type = audio_mir_fn_type(arena, &frame->type, 1, type);
  if (!loop_type) {
    return NULL;
  }
  MirValueId loop =
      audio_mir_extern_ref(&b, "ylc_audio_render_block", loop_type, ctx->app);
  MirValueId args[count + 1];
  args[0] = mir_fn_ref(&b, frame->type, ctx->app, frame);
  for (size_t i = 0; i < count; i++) {
    args[i + 1] = block->params.items[i].value;
  }
  if (mir_call_value(&b, &t_void, ctx->app, loop, loop_type, args, count + 1) ==
      MIR_NO_VALUE) {
    return NULL;
  }
  mir_builder_set_return(&b, mir_const_void(&b, &t_void, ctx->app));
  return block;
}

static Type *audio_mir_kernel_return_type(MirAudioSynthBuildCtx *ctx) {
  if (!ctx || !ctx->lambda || ctx->lambda->tag != AST_LAMBDA) {
    return &t_num;
  }
  Ast *body = ctx->lambda->data.AST_LAMBDA.body;
  if (body && body->type) {
    return body->type;
  }
  if (ctx->lambda->type) {
    Type *ret = fn_return_type(ctx->lambda->type);
    if (ret) {
      return ret;
    }
  }
  return &t_num;
}

static bool audio_mir_set_fn_return_type(MirArena *arena, MirFunction *fn,
                                         Type *return_type) {
  if (!arena || !fn || !return_type) {
    return false;
  }

  size_t params_len = fn->params.len;
  Type *params[params_len ? params_len : 1];

  for (size_t i = 0; i < params_len; i++) {
    params[i] = fn->params.items[i].type ? fn->params.items[i].type : &t_void;
  }

  Type *type = audio_mir_fn_type(arena, params, params_len, return_type);
  if (!type) {
    return false;
  }
  fn->type = type;
  return true;
}

static bool audio_mir_is_tuple_type(Type *type) {
  return type && type->kind == T_CONS && type->data.T_CONS.name &&
         strcmp(type->data.T_CONS.name, TYPE_NAME_TUPLE) == 0;
}

static int audio_mir_type_lanes(Type *type) {
  if (audio_mir_is_tuple_type(type) && type->data.T_CONS.num_args > 0) {
    return type->data.T_CONS.num_args;
  }
  return type && type->kind != T_VOID ? 1 : 0;
}

static int audio_mir_kernel_output_lanes(MirFunction *kernel_fn) {
  Type *return_type = kernel_fn ? fn_return_type(kernel_fn->type) : NULL;
  int lanes = audio_mir_type_lanes(return_type);
  return lanes > 0 ? lanes : 1;
}

static MirFunction *audio_mir_build_kernel_fn(MirAudioSynthBuildCtx *ctx,
                                              Type **input_params,
                                              const char **input_names,
                                              Ast **input_origins,
                                              size_t input_params_len) {
  if (!ctx || !ctx->program || !ctx->program->arena ||
      (input_params_len && (!input_params || !input_names))) {
    return NULL;
  }

  MirArena *arena = ctx->arena ? ctx->arena : ctx->program->arena;
  size_t params_len = input_params_len + 4;
  Type *params[params_len];
  const char *names[params_len];
  Ast *origins[params_len];

  params[0] = &t_ptr;
  names[0] = "node";
  origins[0] = ctx->app;
  params[1] = audio_mir_ptr_to(arena, &t_char);
  names[1] = "state";
  origins[1] = ctx->app;
  params[2] = &t_int;
  names[2] = "frame";
  origins[2] = ctx->app;
  params[3] = &t_num;
  names[3] = "spf";
  origins[3] = ctx->app;
  for (size_t i = 0; i < input_params_len; i++) {
    params[i + 4] = input_params[i] ? input_params[i] : &t_num;
    names[i + 4] = input_names[i] ? input_names[i] : "arg";
    origins[i + 4] =
        input_origins && input_origins[i] ? input_origins[i] : ctx->app;
  }

  Type *type = audio_mir_fn_type(arena, params, params_len,
                                 audio_mir_kernel_return_type(ctx));
  if (!type) {
    return NULL;
  }

  return audio_mir_build_bundle_fn(ctx, "kernel", type, params, names, origins,
                                   params_len, &ctx->kernel_builder);
}

static bool audio_mir_bind_value_name(MirCtx *mir_ctx, const char *name,
                                      MirValueId value) {
  return !name || value == MIR_NO_VALUE ||
         mir_ctx_bind_value(mir_ctx, name, value);
}

static bool audio_mir_bind_frame_abi_params(MirAudioSynthBuildCtx *ctx,
                                            MirCtx *mir_ctx) {
  if (!ctx || !ctx->frame_fn || !mir_ctx || ctx->frame_fn->params.len < 5) {
    return false;
  }

  for (size_t i = 0; i < ctx->frame_fn->params.len; i++) {
    MirParam *param = &ctx->frame_fn->params.items[i];
    if (!audio_mir_bind_value_name(mir_ctx, param->name, param->value)) {
      return false;
    }
  }
  return true;
}

static bool audio_mir_bind_kernel_lambda_param(MirAudioSynthBuildCtx *ctx,
                                               MirCtx *mir_ctx, Ast *pattern,
                                               Type *type,
                                               size_t *kernel_param_index) {
  if (!ctx || !ctx->kernel_fn || !mir_ctx || !pattern || !kernel_param_index) {
    return false;
  }

  switch (pattern->tag) {
  case AST_PLACEHOLDER_ID:
  case AST_VOID:
    return true;
  case AST_IDENTIFIER: {
    (void)type;
    if (*kernel_param_index >= ctx->kernel_fn->params.len) {
      return false;
    }
    MirParam *param = &ctx->kernel_fn->params.items[*kernel_param_index];
    if (param->value == MIR_NO_VALUE ||
        !mir_ctx_bind_value(mir_ctx, pattern->data.AST_IDENTIFIER.value,
                            param->value)) {
      return false;
    }
    (*kernel_param_index)++;
    return true;
  }
  case AST_TUPLE: {
    /* A tuple param is one kernel param (the whole tuple value); destructure
       it into its fields here and bind each sub-pattern, so the kernel ABI
       matches a function of one tuple argument. */
    if (*kernel_param_index >= ctx->kernel_fn->params.len) {
      return false;
    }
    MirParam *param = &ctx->kernel_fn->params.items[*kernel_param_index];
    (*kernel_param_index)++;
    if (param->value == MIR_NO_VALUE) {
      return false;
    }
    for (size_t i = 0; i < pattern->data.AST_LIST.len; i++) {
      Ast *item = pattern->data.AST_LIST.items + i;
      Type *item_type = item->type;
      if (type && type->kind == T_CONS && type->data.T_CONS.args &&
          i < (size_t)type->data.T_CONS.num_args) {
        item_type = type->data.T_CONS.args[i];
      }
      if (!item_type) {
        item_type = &t_num;
      }
      MirValueId field =
          mir_tuple_get(&ctx->kernel_builder, item_type, item, param->value, i);
      if (field == MIR_NO_VALUE) {
        return false;
      }
      /* Bind the sub-pattern (an identifier, or a nested tuple) to the
         extracted field value directly, not to a kernel param. */
      if (item->tag == AST_IDENTIFIER) {
        if (!mir_ctx_bind_value(mir_ctx, item->data.AST_IDENTIFIER.value,
                                field)) {
          return false;
        }
      } else if (item->tag == AST_PLACEHOLDER_ID || item->tag == AST_VOID) {
        /* nothing to bind */
      } else {
        /* Nested tuple/complex sub-patterns in a tuple param are not yet
           supported; treat as a failure so the caller falls back. */
        return false;
      }
    }
    return true;
  }
  default:
    return false;
  }
}

static bool audio_mir_bind_kernel_lambda_params(AudioCompileCtx *audio,
                                                MirCtx *mir_ctx) {
  MirAudioSynthBuildCtx *ctx = audio ? audio->bundle : NULL;
  if (!audio || !ctx || !ctx->kernel_fn || !ctx->lambda ||
      ctx->lambda->tag != AST_LAMBDA || !mir_ctx) {
    return false;
  }

  if (ctx->lambda->type && is_void_func(ctx->lambda->type)) {
    return true;
  }

  Type *fn_type = ctx->lambda->type;
  size_t kernel_param_index = 4 + ctx->capture_count;
  size_t param_index = 0;
  for (AstList *p = ctx->lambda->data.AST_LAMBDA.params; p;
       p = p->next, param_index++) {
    Type *param_type = p->ast ? p->ast->type : &t_num;
    if (fn_type && fn_type->kind == T_FN) {
      param_type = fn_type->data.T_FN.from;
      fn_type = fn_type->data.T_FN.to;
    }
    if (audio_mir_stereo_param(ctx->lambda, param_index)) {
      if (!p->ast || p->ast->tag != AST_IDENTIFIER ||
          kernel_param_index >= ctx->kernel_fn->params.len) {
        return false;
      }

      MirParam *param = &ctx->kernel_fn->params.items[kernel_param_index++];
      MirValueId *lanes = mir_arena_alloc(audio->arena, sizeof(MirValueId) * 2,
                                          __alignof__(MirValueId));
      if (!lanes) {
        return false;
      }
      for (int lane = 0; lane < 2; lane++) {
        lanes[lane] = mir_tuple_get(audio->kernel_builder, &t_num, p->ast,
                                    param->value, (size_t)lane);
        if (lanes[lane] == MIR_NO_VALUE) {
          return false;
        }
      }

      AudioLocalBinding *local =
          mir_arena_alloc(audio->arena, sizeof(AudioLocalBinding),
                          __alignof__(AudioLocalBinding));
      if (!local) {
        return false;
      }
      local->name =
          mir_arena_strdup(audio->arena, p->ast->data.AST_IDENTIFIER.value);
      local->value = (AudioValue){
          .kind = AUDIO_VALUE_MIR,
          .type = param->type,
          .value = param->value,
          .lanes = 2,
          .vec = lanes,
      };
      local->array_size = 0;
      local->next = audio->locals;
      audio->locals = local;
      if (!mir_ctx_bind_value(mir_ctx, local->name, param->value)) {
        return false;
      }
      continue;
    }

    if (!audio_mir_bind_kernel_lambda_param(ctx, mir_ctx, p->ast, param_type,
                                            &kernel_param_index)) {
      return false;
    }
  }
  return true;
}

/* Count the number of kernel params a lambda declares. A tuple-pattern param
   like `(dl, dt)` is ONE param (a tuple value) that the body destructures, not
   one param per field, matching how any other function treats a tuple arg. */
static int audio_mir_lambda_input_count(Ast *lambda) {
  if (!lambda || lambda->tag != AST_LAMBDA || !lambda->type ||
      is_void_func(lambda->type)) {
    return 0;
  }

  int count = 0;
  for (AstList *p = lambda->data.AST_LAMBDA.params; p; p = p->next) {
    if (p->ast && p->ast->tag == AST_PLACEHOLDER_ID) {
      continue;
    }
    count++;
  }
  return count;
}

static const char *audio_mir_lambda_name(MirArena *arena, Ast *lambda,
                                         Ast *source) {
  if (!arena) {
    return "audio_synth";
  }
  if (source && source->tag == AST_LET && source->data.AST_LET.binding &&
      source->data.AST_LET.binding->tag == AST_IDENTIFIER) {
    return mir_arena_strdup(
        arena, source->data.AST_LET.binding->data.AST_IDENTIFIER.value);
  }
  if (lambda && lambda->tag == AST_LAMBDA &&
      lambda->data.AST_LAMBDA.fn_name.chars &&
      lambda->data.AST_LAMBDA.fn_name.length > 0) {
    return mir_arena_strndup(arena, lambda->data.AST_LAMBDA.fn_name.chars,
                             lambda->data.AST_LAMBDA.fn_name.length);
  }
  return mir_arena_strdup(arena, "audio_synth");
}

static Ast *audio_mir_source_lambda(Ast *source) {
  if (!source) {
    return NULL;
  }
  if (source->tag == AST_LAMBDA) {
    return source;
  }
  if (source->tag == AST_LET && source->data.AST_LET.expr &&
      source->data.AST_LET.expr->tag == AST_LAMBDA) {
    return source->data.AST_LET.expr;
  }
  return NULL;
}

static const char *audio_mir_param_name(MirArena *arena, Ast *param,
                                        size_t index) {
  if (param && param->tag == AST_IDENTIFIER &&
      param->data.AST_IDENTIFIER.value) {
    return param->data.AST_IDENTIFIER.value;
  }
  return mir_arena_printf(arena, "arg%zu", index);
}

static bool audio_mir_collect_ctor_params(MirAudioSynthBuildCtx *ctx,
                                          Type **params, const char **names,
                                          Ast **origins, size_t params_len) {
  if (!ctx || !ctx->lambda || ctx->lambda->tag != AST_LAMBDA ||
      (params_len && (!params || !names || !origins))) {
    return false;
  }

  MirArena *arena = ctx->arena ? ctx->arena : ctx->program->arena;
  Type *fn_type = ctx->lambda->type;
  size_t index = 0;

  if (ctx->lambda->type && is_void_func(ctx->lambda->type)) {
    return params_len == 0;
  }

  for (AstList *p = ctx->lambda->data.AST_LAMBDA.params;
       p && index < params_len; p = p->next) {
    Ast *param_ast = p->ast;
    Type *param_type = NULL;
    if (fn_type && fn_type->kind == T_FN) {
      param_type = fn_type->data.T_FN.from;
      fn_type = fn_type->data.T_FN.to;
    }
    if (!param_type && param_ast) {
      param_type = param_ast->type;
    }

    if (param_ast && param_ast->tag == AST_TUPLE) {
      /* A tuple-pattern param is one kernel param carrying the whole tuple;
         the body destructures it. Use the tuple's declared type (a T_CONS). */
      Type *tuple_type = param_type;
      if (!tuple_type) {
        tuple_type = param_ast->type;
      }
      params[index] = tuple_type ? tuple_type : &t_num;
      names[index] = audio_mir_param_name(arena, param_ast, index);
      origins[index] = param_ast;
      index++;
      continue;
    }

    params[index] = param_type ? param_type : &t_num;
    names[index] = audio_mir_param_name(arena, param_ast, index);
    origins[index] = param_ast;
    index++;
  }

  return index == params_len;
}

static void audio_mir_apply_stereo_params(MirArena *arena, Ast *lambda,
                                          Type **params, size_t offset,
                                          size_t count) {
  if (!arena || !lambda || !params) {
    return;
  }

  for (size_t i = 0; i < count; i++) {
    if (audio_mir_stereo_param(lambda, i)) {
      Type *stereo = audio_mir_stereo_type(arena);
      if (stereo) {
        params[offset + i] = stereo;
      }
    }
  }
}

static Ast **audio_mir_collect_lambda_captures(MirArena *arena, Ast *lambda,
                                               size_t *out_count) {
  if (out_count) {
    *out_count = 0;
  }
  if (!arena || !lambda || lambda->tag != AST_LAMBDA ||
      lambda->data.AST_LAMBDA.num_closed_vals <= 0) {
    return NULL;
  }

  size_t count = (size_t)lambda->data.AST_LAMBDA.num_closed_vals;
  Ast **captures =
      mir_arena_alloc(arena, sizeof(Ast *) * count, __alignof__(Ast *));
  if (!captures) {
    return NULL;
  }

  size_t i = 0;
  for (AstList *cv = lambda->data.AST_LAMBDA.closed_vals; cv && i < count;
       cv = cv->next) {
    captures[i++] = cv->ast;
  }

  if (out_count) {
    *out_count = i;
  }
  return captures;
}

static const char *audio_mir_capture_param_name(MirArena *arena, Ast *capture,
                                                size_t index) {
  if (capture && capture->tag == AST_IDENTIFIER &&
      capture->data.AST_IDENTIFIER.value) {
    return capture->data.AST_IDENTIFIER.value;
  }
  return mir_arena_printf(arena, "capture%zu", index);
}

/* Builds the five MIR functions that make up a synth bundle for one `@Audio
   fn`: cons (ctor)  - `audio_mir_build_bundle_fn` ...
   `audio_mir_emit_constructor` init         - `audio_mir_build_bundle_fn`
   (zeroes per-node state) kernel       - `audio_mir_build_kernel_fn` (the
   per-sample body; builtin kernels like sin_osc are emitted into this via
                    `audio->kernel_builder`)
     frame_fn     - `audio_mir_build_frame_fn` + `audio_mir_emit_frame_adapter`
                    (reads inputs, calls kernel, writes output)
     block_fn     - `audio_build_block_fn` loops over the frame adapter
   All are added to the shared `mir_program` so `lower_mir` lowers them with the
   rest of the program. See the file header for the full pipeline. */
static bool audio_mir_build_synth_functions(MirAudioSynthBuildCtx *ctx) {
  if (!ctx || !ctx->program || !ctx->program->arena) {
    return false;
  }

  MirArena *arena = ctx->arena ? ctx->arena : ctx->program->arena;
  size_t num_inputs = (size_t)ctx->num_inputs;

  Type **ctor_params = num_inputs
                           ? mir_arena_alloc(arena, sizeof(Type *) * num_inputs,
                                             __alignof__(Type *))
                           : NULL;
  const char **ctor_param_names =
      num_inputs ? mir_arena_alloc(arena, sizeof(char *) * num_inputs,
                                   __alignof__(char *))
                 : NULL;
  Ast **ctor_param_origins =
      num_inputs ? mir_arena_alloc(arena, sizeof(Ast *) * num_inputs,
                                   __alignof__(Ast *))
                 : NULL;

  if (num_inputs &&
      (!ctor_params || !ctor_param_names || !ctor_param_origins)) {
    return false;
  }
  if (!audio_mir_collect_ctor_params(ctx, ctor_params, ctor_param_names,
                                     ctor_param_origins, num_inputs)) {
    return false;
  }
  ctx->param_names = ctor_param_names;

  /* Keep constructor resources out of the signal graph. */
  ctx->params = num_inputs
                    ? mir_arena_alloc(arena, sizeof(AudioParam) * num_inputs,
                                      __alignof__(AudioParam))
                    : NULL;
  if (num_inputs && !ctx->params) {
    return false;
  }
  for (size_t i = 0; i < num_inputs; i++) {
    ctx->params[i] = (AudioParam){.kind = AUDIO_PARAM_SIGNAL};
    if (is_buffer_ref(ctor_params[i])) {
      ctx->params[i].kind = AUDIO_PARAM_BUFFER;
      continue;
    }
    ctx->params[i].input_index = ctx->signal_count++;
  }

  Type **kernel_params =
      num_inputs ? mir_arena_alloc(arena, sizeof(Type *) * num_inputs,
                                   __alignof__(Type *))
                 : NULL;
  if (num_inputs && !kernel_params) {
    return false;
  }
  for (size_t i = 0; i < num_inputs; i++) {
    kernel_params[i] = ctor_params[i];
  }
  audio_mir_apply_stereo_params(arena, ctx->lambda, kernel_params, 0,
                                num_inputs);

  Type *init_params[] = {audio_mir_ptr_to(arena, &t_char)};
  const char *init_param_names[] = {"state"};

  Type *ctor_type = audio_mir_fn_type(arena, ctor_params, num_inputs, &t_ptr);
  Type *init_type =
      audio_mir_fn_type(arena, init_params,
                        sizeof(init_params) / sizeof(init_params[0]), &t_void);
  if (!ctor_type || !init_type) {
    return false;
  }

  ctx->ctor_fn = audio_mir_build_bundle_fn(ctx, "cons", ctor_type, ctor_params,
                                           ctor_param_names, ctor_param_origins,
                                           num_inputs, &ctx->ctor_builder);
  ctx->init_fn = audio_mir_build_bundle_fn(
      ctx, "init", init_type, init_params, init_param_names, NULL,
      sizeof(init_params) / sizeof(init_params[0]), &ctx->init_builder);
  ctx->kernel_fn = audio_mir_build_kernel_fn(
      ctx, kernel_params, ctor_param_names, ctor_param_origins, num_inputs);
  ctx->frame_fn = audio_mir_build_frame_fn(ctx);
  ctx->block_fn = audio_build_block_fn(ctx);

  return ctx->ctor_fn && ctx->init_fn && ctx->kernel_fn && ctx->block_fn;
}

static bool audio_mir_build_local_synth_functions(MirAudioSynthBuildCtx *ctx) {
  if (!ctx || !ctx->program || !ctx->program->arena) {
    return false;
  }

  MirArena *arena = ctx->arena ? ctx->arena : ctx->program->arena;
  size_t num_inputs = (size_t)ctx->num_inputs;
  size_t capture_count = ctx->capture_count;
  size_t kernel_param_count = capture_count + num_inputs;

  Type **kernel_params =
      kernel_param_count
          ? mir_arena_alloc(arena, sizeof(Type *) * kernel_param_count,
                            __alignof__(Type *))
          : NULL;
  const char **kernel_param_names =
      kernel_param_count
          ? mir_arena_alloc(arena, sizeof(char *) * kernel_param_count,
                            __alignof__(char *))
          : NULL;
  Ast **kernel_param_origins =
      kernel_param_count
          ? mir_arena_alloc(arena, sizeof(Ast *) * kernel_param_count,
                            __alignof__(Ast *))
          : NULL;

  if (kernel_param_count &&
      (!kernel_params || !kernel_param_names || !kernel_param_origins)) {
    return false;
  }

  for (size_t i = 0; i < capture_count; i++) {
    Ast *capture =
        ctx->capture_asts && ctx->capture_asts[i] ? ctx->capture_asts[i] : NULL;
    kernel_params[i] = capture && capture->type ? capture->type : &t_num;
    kernel_param_names[i] = audio_mir_capture_param_name(arena, capture, i);
    kernel_param_origins[i] = capture ? capture : ctx->app;
  }

  if (num_inputs) {
    if (!audio_mir_collect_ctor_params(ctx, kernel_params + capture_count,
                                       kernel_param_names + capture_count,
                                       kernel_param_origins + capture_count,
                                       num_inputs)) {
      return false;
    }
    audio_mir_apply_stereo_params(arena, ctx->lambda, kernel_params,
                                  capture_count, num_inputs);
  }

  Type *ptr_char = audio_mir_ptr_to(arena, &t_char);
  Type *cons_params[] = {ptr_char, &t_int};
  const char *cons_param_names[] = {"parent_state", "state_offset"};
  Type *cons_type =
      audio_mir_fn_type(arena, cons_params,
                        sizeof(cons_params) / sizeof(cons_params[0]), ptr_char);
  Type *init_params[] = {ptr_char};
  const char *init_param_names[] = {"state"};
  Type *init_type =
      audio_mir_fn_type(arena, init_params,
                        sizeof(init_params) / sizeof(init_params[0]), &t_void);
  if (!cons_type || !init_type) {
    return false;
  }

  ctx->ctor_fn = audio_mir_build_bundle_fn(
      ctx, "cons", cons_type, cons_params, cons_param_names, NULL,
      sizeof(cons_params) / sizeof(cons_params[0]), &ctx->ctor_builder);
  ctx->init_fn = audio_mir_build_bundle_fn(
      ctx, "init", init_type, init_params, init_param_names, NULL,
      sizeof(init_params) / sizeof(init_params[0]), &ctx->init_builder);
  ctx->kernel_fn =
      audio_mir_build_kernel_fn(ctx, kernel_params, kernel_param_names,
                                kernel_param_origins, kernel_param_count);

  return ctx->ctor_fn && ctx->init_fn && ctx->kernel_fn;
}

static void audio_mir_compile_ctx_init(AudioCompileCtx *audio,
                                       MirAudioSynthBuildCtx *bundle) {
  if (!audio || !bundle) {
    return;
  }

  memset(audio, 0, sizeof(*audio));
  audio->bundle = bundle;
  audio->program = bundle->program;
  audio->arena = bundle->arena ? bundle->arena : bundle->program->arena;
  audio->app = bundle->app;
  audio->lambda = bundle->lambda;
  audio->parent_ctx = bundle->parent_ctx;
  audio->cons_builder = &bundle->ctor_builder;
  audio->init_builder = &bundle->init_builder;
  audio->kernel_builder = &bundle->kernel_builder;
  audio->frame_builder = &bundle->frame_builder;
  audio->cons_fn = bundle->ctor_fn;
  audio->init_fn = bundle->init_fn;
  audio->kernel_fn = bundle->kernel_fn;
  audio->frame_fn = bundle->frame_fn;
  if (bundle->ctor_fn) {
    audio->bundle_fns[audio->bundle_fns_len++] = bundle->ctor_fn;
  }
  if (bundle->init_fn) {
    audio->bundle_fns[audio->bundle_fns_len++] = bundle->init_fn;
  }
  if (bundle->kernel_fn) {
    audio->bundle_fns[audio->bundle_fns_len++] = bundle->kernel_fn;
  }
  if (bundle->frame_fn) {
    audio->bundle_fns[audio->bundle_fns_len++] = bundle->frame_fn;
  }
  if (bundle->block_fn) {
    audio->bundle_fns[audio->bundle_fns_len++] = bundle->block_fn;
  }
  audio->ptr_char_type = audio_mir_ptr_to(audio->arena, &t_char);
  audio->ptr_double_type = audio_mir_ptr_to(audio->arena, &t_num);
  audio->ptr_ptr_type = audio_mir_ptr_to(audio->arena, &t_ptr);
}

static AudioStateSlot *audio_mir_reserve_state_slot(AudioCompileCtx *audio,
                                                    Type *output_type,
                                                    size_t state_size,
                                                    size_t state_align,
                                                    const char *name) {
  if (!audio || !audio->arena) {
    return NULL;
  }

  if (state_size == 0) {
    state_size = (size_t)audio_mir_sizeof_type(output_type);
  }
  if (state_align == 0) {
    state_align = state_size >= 8 ? 8 : state_size;
  }

  AudioStateSlot *slot = mir_arena_alloc(audio->arena, sizeof(AudioStateSlot),
                                         __alignof__(AudioStateSlot));
  if (!slot) {
    return NULL;
  }

  size_t offset = audio_mir_align_up(audio->state_cursor, state_align);
  *slot = (AudioStateSlot){
      .offset = offset,
      .size = state_size,
      .align = state_align,
      .type = output_type ? output_type : &t_num,
      .name = name ? mir_arena_strdup(audio->arena, name) : NULL,
      .zero_bytes = false,
      .next = audio->state_slots,
  };
  audio->state_slots = slot;
  audio->state_cursor = offset + state_size;
  if (audio->bundle) {
    audio->bundle->state_bytes =
        (int)audio_mir_align_up(audio->state_cursor, 8);
  }
  return slot;
}

static AudioStateSlot *audio_mir_reserve_state_block(AudioCompileCtx *audio,
                                                     size_t state_size,
                                                     size_t state_align,
                                                     const char *name) {
  AudioStateSlot *slot = audio_mir_reserve_state_slot(
      audio, &t_char, state_size, state_align, name);
  if (slot) {
    slot->zero_bytes = true;
  }
  return slot;
}

static MirValueId audio_mir_state_slot_ptr(AudioCompileCtx *audio,
                                           MirBuilder *builder, Ast *origin,
                                           MirValueId state, size_t offset,
                                           Type *pointee) {
  if (!audio || !builder || state == MIR_NO_VALUE) {
    return MIR_NO_VALUE;
  }

  MirValueId offset_value = mir_const_int(builder, &t_int, origin, (int)offset);
  MirValueId byte_ptr = mir_ptr_offset(builder, audio->ptr_char_type, origin,
                                       state, offset_value);
  if (byte_ptr == MIR_NO_VALUE || !pointee || pointee == &t_char) {
    return byte_ptr;
  }

  Type *typed_ptr = audio_mir_ptr_to(audio->arena, pointee);
  if (types_equal(audio->ptr_char_type, typed_ptr)) {
    return byte_ptr;
  }
  return mir_primitive_cast(builder, audio->ptr_char_type, typed_ptr, origin,
                            byte_ptr);
}

static MirValueId audio_mir_zero_value(MirBuilder *builder, Type *type,
                                       Ast *origin) {
  if (!builder || !type) {
    return MIR_NO_VALUE;
  }

  switch (type->kind) {
  case T_BOOL:
    return mir_const_bool(builder, type, origin, false);
  case T_CHAR:
    return mir_const_char(builder, type, origin, 0);
  case T_INT:
    return mir_const_int(builder, type, origin, 0);
  case T_UINT64:
    return mir_const_uint64(builder, type, origin, 0);
  case T_NUM:
    return mir_const_double(builder, type, origin, 0.0);
  default:
    return mir_const_undef(builder, type, origin);
  }
}

static AudioValue audio_mir_value(Type *type, MirValueId value, int lanes) {
  return (AudioValue){
      .kind = AUDIO_VALUE_MIR,
      .type = type,
      .value = value,
      .lanes = lanes,
      .vec = NULL,
      .synth = NULL,
      .partial_synth = NULL,
      .partial = NULL,
  };
}

static AudioValue audio_mir_synth_value(Type *type,
                                        MirAudioSynthSymbol *synth) {
  if (!synth) {
    return AUDIO_VALUE_NULL;
  }
  return (AudioValue){
      .kind = AUDIO_VALUE_SYNTH,
      .type = type,
      .value = MIR_NO_VALUE,
      .lanes = 0,
      .vec = NULL,
      .synth = synth,
      .partial_synth = NULL,
      .partial = NULL,
  };
}

static AudioValue audio_mir_partial_synth_value(Type *type,
                                                AudioPartialSynth *partial) {
  if (!partial || !partial->synth) {
    return AUDIO_VALUE_NULL;
  }
  return (AudioValue){
      .kind = AUDIO_VALUE_PARTIAL_SYNTH,
      .type = type,
      .value = MIR_NO_VALUE,
      .lanes = 0,
      .vec = NULL,
      .synth = NULL,
      .partial_synth = partial,
      .partial = NULL,
  };
}

static bool audio_mir_value_is_valid(AudioValue value) {
  return value.kind == AUDIO_VALUE_SYNTH ||
         value.kind == AUDIO_VALUE_PARTIAL_SYNTH ||
         value.kind == AUDIO_VALUE_PARTIAL_BUILTIN ||
         value.value != MIR_NO_VALUE;
}

static int audio_mir_value_lane_count(AudioValue value) {
  return value.kind == AUDIO_VALUE_MIR && value.lanes > 0 ? value.lanes : 0;
}

static MirValueId audio_mir_value_lane(AudioValue value, int lane) {
  if (value.lanes > 1 && value.vec) {
    return value.vec[lane % value.lanes];
  }
  return value.value;
}

static Type *audio_mir_value_lane_type(AudioValue value, int lane) {
  if (audio_mir_is_tuple_type(value.type) && value.type->data.T_CONS.args &&
      value.type->data.T_CONS.num_args > 0) {
    return value.type->data.T_CONS
        .args[lane % value.type->data.T_CONS.num_args];
  }
  return value.type ? value.type : &t_num;
}

static bool audio_mir_is_primitive_type(Type *type) {
  return type && type->kind <= T_STRING;
}

static Type *audio_mir_array_element_type(Type *array_type) {
  if (!array_type || !is_array_type(array_type) ||
      !array_type->data.T_CONS.args || array_type->data.T_CONS.num_args < 1) {
    return NULL;
  }

  Type *element_type = array_type->data.T_CONS.args[0];
  return element_type && element_type->kind != T_VAR ? element_type : &t_num;
}

static MirValueId audio_mir_cast_if_needed(MirBuilder *builder, Ast *origin,
                                           MirValueId value, Type *from_type,
                                           Type *to_type) {
  if (value == MIR_NO_VALUE || !from_type || !to_type ||
      types_equal(from_type, to_type)) {
    return value;
  }
  if (!audio_mir_is_primitive_type(from_type) ||
      !audio_mir_is_primitive_type(to_type)) {
    return value;
  }
  return mir_primitive_cast(builder, from_type, to_type, origin, value);
}

static void audio_mir_add_state_init(AudioCompileCtx *audio, size_t offset,
                                     Type *type, Ast *expr) {
  if (!audio || !audio->arena || !type || !expr) {
    return;
  }

  AudioStateInitStore *init =
      mir_arena_alloc(audio->arena, sizeof(AudioStateInitStore),
                      __alignof__(AudioStateInitStore));
  if (!init) {
    return;
  }

  *init = (AudioStateInitStore){
      .offset = offset,
      .type = type,
      .expr = expr,
      .next = audio->state_inits,
  };
  audio->state_inits = init;
}

static void audio_mir_add_init_call(AudioCompileCtx *audio,
                                    MirFunction *init_fn, size_t state_offset,
                                    Type *state_type, const char *name) {
  if (!audio || !audio->arena || !init_fn) {
    return;
  }

  AudioInitCall *call = mir_arena_alloc(audio->arena, sizeof(AudioInitCall),
                                        __alignof__(AudioInitCall));
  if (!call) {
    return;
  }

  *call = (AudioInitCall){
      .init_fn = init_fn,
      .state_offset = state_offset,
      .state_type = state_type ? state_type : audio->ptr_char_type,
      .name = name ? mir_arena_strdup(audio->arena, name) : NULL,
      .next = audio->init_calls,
  };
  audio->init_calls = call;
}

static MirValueId audio_mir_const_init_value(AudioCompileCtx *audio,
                                             Type *target_type, Ast *expr) {
  if (!audio || !audio->init_builder || !target_type || !expr) {
    return MIR_NO_VALUE;
  }

  MirBuilder *b = audio->init_builder;
  Type *from_type = target_type;
  MirValueId value = MIR_NO_VALUE;
  switch (expr->tag) {
  case AST_BOOL:
    from_type = &t_bool;
    value = mir_const_bool(b, from_type, expr, expr->data.AST_BOOL.value);
    break;
  case AST_CHAR:
    from_type = &t_char;
    value = mir_const_char(b, from_type, expr, expr->data.AST_CHAR.value);
    break;
  case AST_INT:
    from_type = &t_int;
    value = mir_const_int(b, from_type, expr, expr->data.AST_INT.value);
    break;
  case AST_UINT64:
    from_type = &t_uint64;
    value = mir_const_uint64(b, from_type, expr, expr->data.AST_UINT64.value);
    break;
  case AST_FLOAT:
    from_type = &t_num;
    value = mir_const_float(b, from_type, expr, expr->data.AST_FLOAT.value);
    break;
  case AST_DOUBLE:
    from_type = &t_num;
    value = mir_const_double(b, from_type, expr, expr->data.AST_DOUBLE.value);
    break;
  default:
    return audio_mir_zero_value(b, target_type, expr);
  }

  return audio_mir_cast_if_needed(b, expr, value, from_type, target_type);
}

static void audio_mir_emit_state_init_stores(AudioCompileCtx *audio,
                                             MirValueId state) {
  if (!audio || !audio->init_builder || state == MIR_NO_VALUE) {
    return;
  }

  for (AudioStateInitStore *init = audio->state_inits; init;
       init = init->next) {
    Ast *origin = init->expr ? init->expr : audio->app;
    MirValueId ptr = audio_mir_state_slot_ptr(
        audio, audio->init_builder, origin, state, init->offset, init->type);
    MirValueId value = audio_mir_const_init_value(audio, init->type, origin);
    if (ptr != MIR_NO_VALUE && value != MIR_NO_VALUE) {
      mir_ptr_store(audio->init_builder, origin, ptr, value);
    }
  }
}

static void audio_mir_emit_init_calls(AudioCompileCtx *audio,
                                      AudioInitCall *call,
                                      MirValueId parent_state) {
  if (!audio || !call || parent_state == MIR_NO_VALUE) {
    return;
  }

  audio_mir_emit_init_calls(audio, call->next, parent_state);

  MirValueId child_state =
      audio_mir_state_slot_ptr(audio, audio->init_builder, audio->app,
                               parent_state, call->state_offset, &t_char);
  if (child_state == MIR_NO_VALUE) {
    return;
  }
  if (call->state_type &&
      !types_equal(call->state_type, audio->ptr_char_type)) {
    child_state = mir_primitive_cast(audio->init_builder, audio->ptr_char_type,
                                     call->state_type, audio->app, child_state);
  }
  if (child_state == MIR_NO_VALUE) {
    return;
  }

  MirValueId init_ref =
      audio_mir_fn_ref(audio, audio->init_builder, call->init_fn->type,
                       audio->app, call->init_fn);
  mir_call_value(audio->init_builder, &t_void, audio->app, init_ref,
                 call->init_fn->type, (MirValueId[]){child_state}, 1);
}

static void audio_mir_emit_memzero(AudioCompileCtx *audio, Ast *origin,
                                   MirValueId ptr, size_t size) {
  if (!audio || !audio->init_builder || ptr == MIR_NO_VALUE || size == 0 ||
      size > (size_t)INT_MAX) {
    return;
  }

  Type *params[] = {audio->ptr_char_type, &t_int};
  Type *memzero_type = audio_mir_fn_type(
      audio->arena, params, sizeof(params) / sizeof(params[0]), &t_void);
  MirValueId memzero_fn = audio_mir_extern_ref(
      audio->init_builder, "ylc_audio_memzero", memzero_type, origin);
  MirValueId size_value =
      mir_const_int(audio->init_builder, &t_int, origin, (int)size);
  if (memzero_fn == MIR_NO_VALUE || size_value == MIR_NO_VALUE) {
    return;
  }

  MirValueId args[] = {ptr, size_value};
  mir_call_value(audio->init_builder, &t_void, origin, memzero_fn, memzero_type,
                 args, sizeof(args) / sizeof(args[0]));
}

static MirValueId audio_mir_array_view(AudioCompileCtx *audio, Ast *origin,
                                       Type *array_type, int size,
                                       MirValueId data_ptr) {
  if (!audio || !audio->kernel_builder || !array_type ||
      data_ptr == MIR_NO_VALUE) {
    return MIR_NO_VALUE;
  }

  MirValueIdVec fields = {0};
  mir_value_id_vec_push(
      audio->arena, &fields,
      mir_const_int(audio->kernel_builder, &t_int, origin, size));

  mir_value_id_vec_push(
      audio->arena, &fields,
      mir_const_int(audio->kernel_builder, &t_int, origin, 0));

  mir_value_id_vec_push(audio->arena, &fields, data_ptr);

  return mir_tuple(audio->kernel_builder, array_type, origin, fields);
}

static AudioValue audio_mir_array_literal(AudioCompileCtx *audio, Ast *ast) {
  if (ast->tag != AST_ARRAY || !is_array_type(ast->type)) {
    return AUDIO_VALUE_NULL;
  }

  Type *element_type = audio_mir_array_element_type(ast->type);

  if (!element_type) {
    return AUDIO_VALUE_NULL;
  }

  int len = (int)ast->data.AST_LIST.len;
  int element_size = audio_mir_sizeof_type(element_type);
  size_t state_size = (size_t)(len > 0 ? len : 1) * (size_t)element_size;
  if (state_size > (size_t)INT_MAX) {
    fprintf(stderr, "audio_jit: array literal state is too large\n");
    return AUDIO_VALUE_NULL;
  }
  int element_align = audio_mir_alignof_type(element_type);
  size_t state_align = element_align >= 8 ? 8 : (size_t)element_align;
  AudioStateSlot *slot = audio_mir_reserve_state_slot(
      audio, element_type, state_size, state_align, "array.literal");
  if (!slot) {
    return AUDIO_VALUE_NULL;
  }

  /* Composite (tuple/array) elements carry runtime values built in the kernel
     builder (e.g. a `(delay_line secs, dt)` tuple where the delay buffer is a
     state slot and the element is an assembled array-view tuple). Those cannot
     be initialized through the deferred AST init path (which only stores
     primitive constants), so lower each element through audio_mir_expr and
     store the resulting MIR value into its slot offset directly. Primitive
     elements keep the cheaper deferred-init path. */
  bool composite = !audio_mir_is_primitive_type(element_type);

  for (int i = 0; i < len; i++) {
    Ast *item = ast->data.AST_LIST.items + i;
    if (composite) {
      AudioValue value = audio_mir_expr(audio, item);
      if (!audio_mir_value_is_valid(value) || value.value == MIR_NO_VALUE ||
          audio_mir_value_lane_count(value) != 1) {
        return AUDIO_VALUE_NULL;
      }
      MirValueId element_ptr = audio_mir_state_slot_ptr(
          audio, audio->kernel_builder, ast, audio->state_param,
          slot->offset + (size_t)i * (size_t)element_size, element_type);
      if (element_ptr == MIR_NO_VALUE) {
        return AUDIO_VALUE_NULL;
      }
      if (mir_ptr_store(audio->kernel_builder, ast, element_ptr, value.value) ==
          MIR_NO_VALUE) {
        return AUDIO_VALUE_NULL;
      }
    } else {
      audio_mir_add_state_init(audio,
                               slot->offset + (size_t)i * (size_t)element_size,
                               element_type, item);
    }
  }

  MirValueId data_ptr =
      audio_mir_state_slot_ptr(audio, audio->kernel_builder, ast,
                               audio->state_param, slot->offset, element_type);

  MirValueId array = audio_mir_array_view(audio, ast, ast->type, len, data_ptr);

  return audio_mir_value(ast->type, array, 1);
}

static bool audio_mir_static_array_fill_len(Ast *size_ast, int *out_len) {
  if (!size_ast || !out_len) {
    return false;
  }

  switch (size_ast->tag) {
  case AST_INT:
    if (size_ast->data.AST_INT.value < 0) {
      return false;
    }
    *out_len = size_ast->data.AST_INT.value;
    return true;
  case AST_UINT64:
    if (size_ast->data.AST_UINT64.value > (uint64_t)INT_MAX) {
      return false;
    }
    *out_len = (int)size_ast->data.AST_UINT64.value;
    return true;
  default:
    return false;
  }
}

static AudioValue audio_mir_array_fill_const(AudioCompileCtx *audio, Ast *app) {
  if (app->tag != AST_APPLICATION || app->data.AST_APPLICATION.len != 2 ||
      !is_array_type(app->type)) {
    return AUDIO_VALUE_NULL;
  }

  Ast *args = app->data.AST_APPLICATION.args;
  int len = 0;
  if (!audio_mir_static_array_fill_len(args, &len)) {
    fprintf(stderr,
            "audio_jit: array_fill_const size must be a static integer\n");
    return AUDIO_VALUE_NULL;
  }

  Type *element_type = audio_mir_array_element_type(app->type);
  if (!element_type) {
    return AUDIO_VALUE_NULL;
  }

  int element_size = audio_mir_sizeof_type(element_type);
  size_t state_size = (size_t)(len > 0 ? len : 1) * (size_t)element_size;
  if (state_size > (size_t)INT_MAX) {
    fprintf(stderr, "audio_jit: array_fill_const state is too large\n");
    return AUDIO_VALUE_NULL;
  }
  int element_align = audio_mir_alignof_type(element_type);
  size_t state_align = element_align >= 8 ? 8 : (size_t)element_align;
  AudioStateSlot *slot = audio_mir_reserve_state_slot(
      audio, element_type, state_size, state_align, "array.fill_const");
  if (!slot) {
    return AUDIO_VALUE_NULL;
  }

  Ast *fill = args + 1;
  for (int i = 0; i < len; i++) {
    audio_mir_add_state_init(audio,
                             slot->offset + (size_t)i * (size_t)element_size,
                             element_type, fill);
  }

  MirValueId data_ptr =
      audio_mir_state_slot_ptr(audio, audio->kernel_builder, app,
                               audio->state_param, slot->offset, element_type);
  MirValueId array = audio_mir_array_view(audio, app, app->type, len, data_ptr);
  return audio_mir_value(app->type, array, 1);
}

/* array_fill N (fn i -> expr): build a compile-time-sized array whose elements
   are generated by applying `fn i -> expr` for i = 0..N-1. Unlike
   array_fill_const (one constant value), each element is a distinct computed
   expression with the index substituted as a compile-time constant.

   The array lives in the synth's per-node state block (reserved once, like an
   array literal): each element is evaluated in the kernel builder with `i`
   bound to a const int and stored into its slot offset, then the array is
   returned as an array-view value `{size, offset, data_ptr}` (single lane).
   This keeps array_fill returning an *array*, not a multi-channel signal;
   `~` turns an array into a multi-channel value (see multichannel_operator). */
static bool audio_mir_bind_local_value(AudioCompileCtx *audio, Ast *binding,
                                       AudioValue value, Ast *expr);
static AudioValue audio_mir_array_fill(AudioCompileCtx *audio, Ast *app) {
  if (!audio || app->tag != AST_APPLICATION ||
      app->data.AST_APPLICATION.len != 2 || !is_array_type(app->type)) {
    return AUDIO_VALUE_NULL;
  }

  Ast *args = app->data.AST_APPLICATION.args;
  int len = 0;
  if (!audio_mir_static_array_fill_len(args, &len) || len <= 0) {
    fprintf(stderr, "audio_jit: array_fill size must be a static integer\n");
    return AUDIO_VALUE_NULL;
  }

  Ast *gen_ast = args + 1;
  if (!gen_ast || gen_ast->tag != AST_LAMBDA ||
      !gen_ast->data.AST_LAMBDA.body || !gen_ast->data.AST_LAMBDA.params ||
      !gen_ast->data.AST_LAMBDA.params->ast) {
    fprintf(stderr,
            "audio_jit: array_fill generator must be a single-arg lambda\n");
    return AUDIO_VALUE_NULL;
  }

  Type *element_type = audio_mir_array_element_type(app->type);
  if (!element_type) {
    return AUDIO_VALUE_NULL;
  }
  int element_size = audio_mir_sizeof_type(element_type);
  size_t state_size = (size_t)(len > 0 ? len : 1) * (size_t)element_size;
  if (state_size > (size_t)INT_MAX) {
    fprintf(stderr, "audio_jit: array_fill state is too large\n");
    return AUDIO_VALUE_NULL;
  }
  int element_align = audio_mir_alignof_type(element_type);
  size_t state_align = element_align >= 8 ? 8 : (size_t)element_align;
  AudioStateSlot *slot = audio_mir_reserve_state_slot(
      audio, element_type, state_size, state_align, "array.fill");
  if (!slot) {
    return AUDIO_VALUE_NULL;
  }

  Ast *binding = gen_ast->data.AST_LAMBDA.params->ast;
  Ast *body = gen_ast->data.AST_LAMBDA.body;

  AudioLocalBinding *outer_locals = audio->locals;
  for (int i = 0; i < len; i++) {
    /* Bind `i` to a compile-time const int for this iteration, evaluate the
       generator body, and store the resulting value into its slot offset. */
    MirValueId idx_value =
        mir_const_int(audio->kernel_builder, &t_int, body, i);
    AudioValue idx_audio = audio_mir_value(&t_int, idx_value, 1);
    if (!audio_mir_bind_local_value(audio, binding, idx_audio, gen_ast)) {
      audio->locals = outer_locals;
      return AUDIO_VALUE_NULL;
    }

    AudioValue elem = audio_mir_expr(audio, body);
    if (!audio_mir_value_is_valid(elem) || elem.value == MIR_NO_VALUE ||
        audio_mir_value_lane_count(elem) != 1) {
      audio->locals = outer_locals;
      return AUDIO_VALUE_NULL;
    }
    MirValueId element_ptr = audio_mir_state_slot_ptr(
        audio, audio->kernel_builder, app, audio->state_param,
        slot->offset + (size_t)i * (size_t)element_size, element_type);
    if (element_ptr == MIR_NO_VALUE ||
        mir_ptr_store(audio->kernel_builder, app, element_ptr, elem.value) ==
            MIR_NO_VALUE) {
      audio->locals = outer_locals;
      return AUDIO_VALUE_NULL;
    }
  }
  audio->locals = outer_locals;

  MirValueId data_ptr =
      audio_mir_state_slot_ptr(audio, audio->kernel_builder, app,
                               audio->state_param, slot->offset, element_type);
  MirValueId array = audio_mir_array_view(audio, app, app->type, len, data_ptr);
  return audio_mir_value(app->type, array, 1);
}

static AudioValue audio_mir_delay_line(AudioCompileCtx *audio, Ast *app) {
  if (app->tag != AST_APPLICATION || app->data.AST_APPLICATION.len != 1 ||
      !is_array_type(app->type)) {
    return AUDIO_VALUE_NULL;
  }

  Ast *secs_ast = app->data.AST_APPLICATION.args;
  AudioValue secs_value = audio_mir_expr(audio, secs_ast);
  if (!audio_mir_value_is_valid(secs_value) ||
      audio_mir_value_lane_count(secs_value) != 1) {
    fprintf(
        stderr,
        "audio_jit: delay_line expects a constant scalar size in seconds\n");
    return AUDIO_VALUE_NULL;
  }

  double secs = 0.0;
  if (!audio_mir_value_const_double(audio, secs_value.value, &secs) ||
      !isfinite(secs) || secs <= 0.0) {
    fprintf(stderr,
            "audio_jit: delay_line size must be a constant > 0 seconds\n");
    return AUDIO_VALUE_NULL;
  }

  int sample_rate = ctx_sample_rate();
  if (sample_rate <= 0) {
    sample_rate = 48000;
  }
  double samples_f = ceil(secs * (double)sample_rate);
  if (!isfinite(samples_f) || samples_f > (double)INT_MAX) {
    fprintf(stderr, "audio_jit: delay_line size is too large\n");
    return AUDIO_VALUE_NULL;
  }

  int len = (int)samples_f;
  if (len < 1) {
    len = 1;
  }

  Type *element_type = &t_num;
  size_t state_size = (size_t)len * sizeof(double);
  if (state_size > (size_t)INT_MAX) {
    fprintf(stderr, "audio_jit: delay_line state is too large\n");
    return AUDIO_VALUE_NULL;
  }

  AudioStateSlot *slot =
      audio_mir_reserve_state_block(audio, state_size, 8, "delay_line.buf");
  if (!slot) {
    return AUDIO_VALUE_NULL;
  }

  MirValueId data_ptr =
      audio_mir_state_slot_ptr(audio, audio->kernel_builder, app,
                               audio->state_param, slot->offset, element_type);
  MirValueId array = audio_mir_array_view(audio, app, app->type, len, data_ptr);
  return audio_mir_value(app->type, array, 1);
}

static AudioValue audio_mir_array_size_value(AudioCompileCtx *audio, Ast *app) {
  if (!audio || !app || app->data.AST_APPLICATION.len != 1) {
    return AUDIO_VALUE_NULL;
  }

  AudioValue array = audio_mir_expr(audio, app->data.AST_APPLICATION.args);
  if (array.value == MIR_NO_VALUE) {
    return AUDIO_VALUE_NULL;
  }

  MirValueId size =
      mir_tuple_get(audio->kernel_builder, &t_int, app, array.value, 0);
  return audio_mir_value(&t_int, size, 1);
}

static AudioValue audio_mir_array_at_value(AudioCompileCtx *audio, Ast *app) {
  if (!audio || !app || app->data.AST_APPLICATION.len != 2) {
    return AUDIO_VALUE_NULL;
  }

  Ast *args = app->data.AST_APPLICATION.args;
  AudioValue array = audio_mir_expr(audio, args);
  AudioValue index = audio_mir_expr(audio, args + 1);
  Type *element_type =
      audio_mir_array_element_type(array.type ? array.type : args->type);
  if (array.value == MIR_NO_VALUE || index.value == MIR_NO_VALUE ||
      !element_type || audio_mir_value_lane_count(index) != 1) {
    return AUDIO_VALUE_NULL;
  }

  MirValueId index_value =
      audio_mir_cast_if_needed(audio->kernel_builder, app, index.value,
                               audio_mir_value_lane_type(index, 0), &t_int);
  MirValueId array_offset =
      mir_tuple_get(audio->kernel_builder, &t_int, app, array.value, 1);
  MirValueId element_index =
      mir_iadd(audio->kernel_builder, &t_int, app, array_offset, index_value);
  Type *ptr_type = audio_mir_ptr_to(audio->arena, element_type);
  MirValueId data_ptr =
      mir_tuple_get(audio->kernel_builder, ptr_type, app, array.value, 2);
  MirValueId element_ptr = mir_ptr_offset(audio->kernel_builder, ptr_type, app,
                                          data_ptr, element_index);
  MirValueId element =
      mir_ptr_load(audio->kernel_builder, app->type ? app->type : element_type,
                   app, element_ptr);
  return audio_mir_value(app->type ? app->type : element_type, element, 1);
}

static AudioValue audio_mir_array_set_value(AudioCompileCtx *audio, Ast *app) {
  if (!audio || !app || app->data.AST_APPLICATION.len != 3) {
    return AUDIO_VALUE_NULL;
  }

  Ast *args = app->data.AST_APPLICATION.args;
  AudioValue array = audio_mir_expr(audio, args);
  AudioValue index = audio_mir_expr(audio, args + 1);
  AudioValue value = audio_mir_expr(audio, args + 2);
  Type *element_type =
      audio_mir_array_element_type(array.type ? array.type : args->type);
  if (array.value == MIR_NO_VALUE || index.value == MIR_NO_VALUE ||
      value.value == MIR_NO_VALUE || !element_type ||
      audio_mir_value_lane_count(index) != 1 ||
      audio_mir_value_lane_count(value) != 1) {
    return AUDIO_VALUE_NULL;
  }

  MirValueId index_value =
      audio_mir_cast_if_needed(audio->kernel_builder, app, index.value,
                               audio_mir_value_lane_type(index, 0), &t_int);
  MirValueId array_offset =
      mir_tuple_get(audio->kernel_builder, &t_int, app, array.value, 1);
  MirValueId element_index =
      mir_iadd(audio->kernel_builder, &t_int, app, array_offset, index_value);
  MirValueId stored = audio_mir_cast_if_needed(
      audio->kernel_builder, args + 2, value.value,
      audio_mir_value_lane_type(value, 0), element_type);
  Type *ptr_type = audio_mir_ptr_to(audio->arena, element_type);
  MirValueId data_ptr =
      mir_tuple_get(audio->kernel_builder, ptr_type, app, array.value, 2);
  MirValueId element_ptr = mir_ptr_offset(audio->kernel_builder, ptr_type, app,
                                          data_ptr, element_index);
  if (mir_ptr_store(audio->kernel_builder, app, element_ptr, stored) ==
      MIR_NO_VALUE) {
    return AUDIO_VALUE_NULL;
  }

  return array;
}

static MirValueId *audio_mir_alloc_lane_values(AudioCompileCtx *audio,
                                               int lanes) {
  if (!audio || !audio->arena || lanes <= 0) {
    return NULL;
  }
  return mir_arena_alloc(audio->arena, sizeof(MirValueId) * (size_t)lanes,
                         __alignof__(MirValueId));
}

static Type *audio_mir_tuple_type(AudioCompileCtx *audio, Type *preferred,
                                  Type *lane_type, int lanes) {
  if (audio_mir_is_tuple_type(preferred) &&
      preferred->data.T_CONS.num_args == lanes) {
    return preferred;
  }

  Type **items = mir_arena_alloc(audio->arena, sizeof(Type *) * (size_t)lanes,
                                 __alignof__(Type *));
  Type *type = mir_arena_alloc(audio->arena, sizeof(Type), __alignof__(Type));
  if (!items || !type) {
    return preferred ? preferred : &t_num;
  }

  for (int i = 0; i < lanes; i++) {
    items[i] = lane_type ? lane_type : &t_num;
  }
  memset(type, 0, sizeof(*type));
  type->kind = T_CONS;
  type->data.T_CONS.name = TYPE_NAME_TUPLE;
  type->data.T_CONS.args = items;
  type->data.T_CONS.num_args = lanes;
  return type;
}

static AudioValue audio_mir_multi_value_typed(AudioCompileCtx *audio,
                                              Ast *origin, Type *type,
                                              Type *lane_type,
                                              MirValueId *values, int lanes) {
  if (!values || lanes <= 0) {
    return AUDIO_VALUE_NULL;
  }
  if (lanes == 1) {
    return audio_mir_value(lane_type ? lane_type : &t_num, values[0], 1);
  }

  MirValueIdVec items = {0};
  for (int i = 0; i < lanes; i++) {
    mir_value_id_vec_push(audio->arena, &items, values[i]);
  }
  Type *tuple_type = audio_mir_tuple_type(audio, type, lane_type, lanes);
  MirValueId tuple =
      mir_tuple(audio->kernel_builder, tuple_type, origin, items);
  return (AudioValue){
      .kind = AUDIO_VALUE_MIR,
      .type = tuple_type,
      .value = tuple,
      .lanes = lanes,
      .vec = values,
      .synth = NULL,
      .partial_synth = NULL,
      .partial = NULL,
  };
}

static AudioValue audio_mir_multi_value(AudioCompileCtx *audio, Ast *origin,
                                        Type *type, MirValueId *values,
                                        int lanes) {
  return audio_mir_multi_value_typed(audio, origin, type, &t_num, values,
                                     lanes);
}

static AudioValue *audio_mir_lookup_local(AudioCompileCtx *audio,
                                          const char *name) {
  if (!name) {
    return NULL;
  }
  for (AudioLocalBinding *binding = audio->locals; binding;
       binding = binding->next) {
    if (binding->name && strcmp(binding->name, name) == 0) {
      return &binding->value;
    }
  }
  return NULL;
}

static AudioLocalBinding *audio_mir_lookup_local_binding(AudioCompileCtx *audio,
                                                         const char *name) {
  if (!name) {
    return NULL;
  }
  for (AudioLocalBinding *binding = audio->locals; binding;
       binding = binding->next) {
    if (binding->name && strcmp(binding->name, name) == 0) {
      return binding;
    }
  }
  return NULL;
}

/* Compute the compile-time element count for an expression that creates a
   fixed-size array (array literal, array_fill_const, or array_fill with a
   static size). Returns 0 if the size is not statically known. */
static int audio_mir_expr_array_size(AudioCompileCtx *audio, Ast *expr) {
  if (!expr) {
    return 0;
  }

  if (expr->tag == AST_ARRAY) {
    return (int)expr->data.AST_LIST.len;
  }

  if (expr->tag == AST_APPLICATION) {
    Ast *fn = expr->data.AST_APPLICATION.function;
    if (fn && fn->tag == AST_IDENTIFIER && fn->data.AST_IDENTIFIER.value &&
        expr->data.AST_APPLICATION.len == 2) {
      const char *name = fn->data.AST_IDENTIFIER.value;
      if (strcmp(name, "array_fill_const") == 0 ||
          strcmp(name, "array_fill") == 0) {
        int len = 0;
        if (audio_mir_static_array_fill_len(expr->data.AST_APPLICATION.args,
                                            &len)) {
          return len;
        }
      }
    }
  }

  if (expr->tag == AST_IDENTIFIER && audio) {
    AudioLocalBinding *b =
        audio_mir_lookup_local_binding(audio, expr->data.AST_IDENTIFIER.value);
    if (b) {
      return b->array_size;
    }
  }

  return 0;
}

static bool audio_mir_bind_local_value(AudioCompileCtx *audio, Ast *binding,
                                       AudioValue value, Ast *expr) {
  if (!audio || !binding || !audio_mir_value_is_valid(value)) {
    return false;
  }
  if (binding->tag == AST_PLACEHOLDER_ID) {
    return true;
  }
  if (binding->tag != AST_IDENTIFIER) {
    return false;
  }
  if (binding->data.AST_IDENTIFIER.length == 1 &&
      binding->data.AST_IDENTIFIER.value &&
      binding->data.AST_IDENTIFIER.value[0] == '_') {
    return true;
  }

  AudioLocalBinding *local = mir_arena_alloc(
      audio->arena, sizeof(AudioLocalBinding), __alignof__(AudioLocalBinding));
  if (!local) {
    return false;
  }
  local->name =
      mir_arena_strdup(audio->arena, binding->data.AST_IDENTIFIER.value);
  local->value = value;
  local->array_size = audio_mir_expr_array_size(audio, expr);
  local->next = audio->locals;
  audio->locals = local;

  if (value.kind == AUDIO_VALUE_MIR && value.value != MIR_NO_VALUE &&
      audio->mir_ctx) {
    return mir_ctx_bind_value(audio->mir_ctx,
                              binding->data.AST_IDENTIFIER.value, value.value);
  }
  return true;
}

static bool audio_mir_is_ptr_type(Type *type) {
  return type && type->kind == T_CONS && type->data.T_CONS.name &&
         strcmp(type->data.T_CONS.name, TYPE_NAME_PTR) == 0;
}

static MirValueId audio_mir_value_as_node(MirBuilder *builder, Ast *origin,
                                          MirValueId value, Type *type) {
  if (audio_mir_is_ptr_type(type) || value == MIR_NO_VALUE) {
    return value;
  }

  if (!type || type->kind != T_NUM) {
    value = mir_primitive_cast(builder, type ? type : &t_num, &t_num, origin,
                               value);
  }

  Type *params[] = {&t_num};
  Type *const_sig_type = audio_mir_fn_type(
      builder->fn->arena, params, sizeof(params) / sizeof(params[0]), &t_ptr);
  MirValueId const_sig =
      audio_mir_extern_ref(builder, "const_sig", const_sig_type, origin);
  return mir_call_value(builder, &t_ptr, origin, const_sig, const_sig_type,
                        (MirValueId[]){value}, 1);
}

static MirValueId audio_mir_call_unary_node(MirBuilder *builder, Ast *origin,
                                            const char *name,
                                            MirValueId input) {
  Type *params[] = {&t_ptr};
  Type *type = audio_mir_fn_type(builder->fn->arena, params,
                                 sizeof(params) / sizeof(params[0]), &t_ptr);
  MirValueId node_fn = audio_mir_extern_ref(builder, name, type, origin);
  return mir_call_value(builder, &t_ptr, origin, node_fn, type,
                        (MirValueId[]){input}, 1);
}

static AudioValue audio_mir_wrap_mir_value(AudioCompileCtx *audio, Ast *origin,
                                           Type *type, MirValueId value) {
  if (!audio || !audio->kernel_builder || value == MIR_NO_VALUE) {
    return AUDIO_VALUE_NULL;
  }

  type = type ? type : (origin && origin->type ? origin->type : &t_num);
  if (audio_mir_is_tuple_type(type) && type->data.T_CONS.args &&
      type->data.T_CONS.num_args > 0) {
    /* A plain data tuple wrapped from a MIR value is a single composite value
       (lanes == 1), NOT a vector of parallel audio lanes. Only multichannel
       expansion (`~[...]`) produces lane tuples, and it builds them explicitly
       via audio_mir_multi_value, not here. Treating a data tuple like an
       `(Array, Double)` element of an array_map collection as N lanes would
       split it into per-field calls, which is wrong: the value is one argument
       a function destructures itself. Keep the whole tuple as one lane. */
    return audio_mir_value(type, value, 1);
  }

  return audio_mir_value(type, value, 1);
}

static AudioValue audio_mir_mir_expr(AudioCompileCtx *audio, Ast *ast) {
  if (!audio || !audio->kernel_builder || !ast) {
    return AUDIO_VALUE_NULL;
  }

  MirValueId value = mir_expr(audio->kernel_builder, ast, audio->mir_ctx);
  return audio_mir_wrap_mir_value(audio, ast, ast->type ? ast->type : &t_num,
                                  value);
}

static const char *audio_mir_application_name(Ast *app) {
  if (!app || app->tag != AST_APPLICATION) {
    return NULL;
  }
  Ast *fn = app->data.AST_APPLICATION.function;
  if (fn && fn->tag == AST_IDENTIFIER) {
    return fn->data.AST_IDENTIFIER.value;
  }
  return NULL;
}

static const char *audio_mir_callable_name(Ast *fn) {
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

static const char *audio_mir_application_callable_name(Ast *app) {
  return app && app->tag == AST_APPLICATION
             ? audio_mir_callable_name(app->data.AST_APPLICATION.function)
             : NULL;
}

static bool audio_mir_application_has_unit_arg(Ast *app) {
  return app && app->tag == AST_APPLICATION &&
         app->data.AST_APPLICATION.len == 1 && app->data.AST_APPLICATION.args &&
         app->data.AST_APPLICATION.args->tag == AST_VOID;
}

static size_t audio_mir_application_value_arg_count(Ast *app) {
  return audio_mir_application_has_unit_arg(app)
             ? 0
             : (app ? (size_t)app->data.AST_APPLICATION.len : 0);
}

/* Lower all arguments of an application AST into a heap-allocated AudioValue
   array, validating each. Returns NULL on failure. */
static AudioValue *audio_mir_lower_app_args(AudioCompileCtx *audio, Ast *app,
                                            size_t *out_argc) {
  size_t argc = audio_mir_application_value_arg_count(app);
  *out_argc = argc;
  AudioValue *args =
      argc ? mir_arena_alloc(audio->arena, sizeof(AudioValue) * argc,
                             __alignof__(AudioValue))
           : NULL;
  if (argc && !args) {
    return NULL;
  }
  for (size_t i = 0; i < argc; i++) {
    args[i] = audio_mir_expr(audio, app->data.AST_APPLICATION.args + i);
    if (!audio_mir_value_is_valid(args[i])) {
      return NULL;
    }
  }
  return args;
}

static MirAudioSynthSymbol *audio_mir_ast_audio_symbol(AudioCompileCtx *audio,
                                                       Ast *fn) {
  if (!audio || !audio->program || !audio->mir_ctx || !fn ||
      (fn->tag != AST_IDENTIFIER && fn->tag != AST_RECORD_ACCESS)) {
    return NULL;
  }

  MirSymbol *symbol =
      mir_resolve_ast_symbol(audio->kernel_builder, fn, audio->mir_ctx);

  if (!symbol && audio->parent_ctx && audio->parent_ctx != audio->mir_ctx) {
    symbol =
        mir_resolve_ast_symbol(audio->kernel_builder, fn, audio->parent_ctx);
  }
  if (!symbol || symbol->kind != MIR_SYMBOL_CUSTOM ||
      symbol->as.custom.handler != MirAudioSynthSymbolHandler) {
    return NULL;
  }

  return (MirAudioSynthSymbol *)symbol->as.custom.data;
}

static MirAudioSynthSymbol *
audio_mir_application_audio_symbol(AudioCompileCtx *audio, Ast *app) {
  if (!audio || !audio->program || !audio->mir_ctx || !app ||
      app->tag != AST_APPLICATION || !app->data.AST_APPLICATION.function) {
    return NULL;
  }

  Ast *fn = app->data.AST_APPLICATION.function;
  while (fn && fn->tag == AST_APPLICATION) {
    fn = fn->data.AST_APPLICATION.function;
  }
  if (fn->tag != AST_IDENTIFIER && fn->tag != AST_RECORD_ACCESS) {
    return NULL;
  }
  return audio_mir_ast_audio_symbol(audio, fn);
}

static bool audio_mir_application_is_partial(Ast *app) {
  return app && app->tag == AST_APPLICATION &&
         app->data.AST_APPLICATION.function &&
         app->data.AST_APPLICATION.function->type &&
         application_is_partial(app);
}

static Ast *audio_mir_application_root_function(Ast *app) {
  Ast *fn = app;
  while (fn && fn->tag == AST_APPLICATION) {
    fn = fn->data.AST_APPLICATION.function;
  }
  return fn;
}

static size_t audio_mir_application_flat_arg_count(Ast *app) {
  if (!app || app->tag != AST_APPLICATION) {
    return 0;
  }

  size_t count = app->data.AST_APPLICATION.len;
  Ast *fn = app->data.AST_APPLICATION.function;
  if (fn && fn->tag == AST_APPLICATION) {
    count += audio_mir_application_flat_arg_count(fn);
  }
  return count;
}

static size_t audio_mir_application_collect_flat_args(Ast *app, Ast *args,
                                                      size_t offset) {
  if (!app || app->tag != AST_APPLICATION) {
    return offset;
  }

  Ast *fn = app->data.AST_APPLICATION.function;
  if (fn && fn->tag == AST_APPLICATION) {
    offset = audio_mir_application_collect_flat_args(fn, args, offset);
  }

  for (size_t i = 0; i < app->data.AST_APPLICATION.len; i++) {
    args[offset++] = app->data.AST_APPLICATION.args[i];
  }
  return offset;
}

static Ast *audio_mir_application_flatten_if_saturated(AudioCompileCtx *audio,
                                                       Ast *app) {
  if (!audio || !audio->arena || !app || app->tag != AST_APPLICATION ||
      !app->data.AST_APPLICATION.function ||
      app->data.AST_APPLICATION.function->tag != AST_APPLICATION) {
    return app;
  }

  Ast *root = audio_mir_application_root_function(app);
  if (!root || !root->type || root->type->kind != T_FN) {
    return app;
  }

  size_t arg_count = audio_mir_application_flat_arg_count(app);
  int expected = fn_type_args_len(root->type);
  if (expected <= 0 || arg_count > (size_t)expected) {
    return app;
  }

  Ast *flat = mir_arena_alloc(audio->arena, sizeof(Ast), __alignof__(Ast));
  Ast *args = arg_count ? mir_arena_alloc(audio->arena, sizeof(Ast) * arg_count,
                                          __alignof__(Ast))
                        : NULL;
  if (!flat || (arg_count && !args)) {
    return app;
  }

  *flat = *app;
  flat->data.AST_APPLICATION.function = root;
  flat->data.AST_APPLICATION.args = args;
  flat->data.AST_APPLICATION.len = arg_count;
  audio_mir_application_collect_flat_args(app, args, 0);
  return flat;
}

static Ast *audio_mir_application_flatten_any(AudioCompileCtx *audio,
                                              Ast *app) {
  if (!audio || !audio->arena || !app || app->tag != AST_APPLICATION ||
      !app->data.AST_APPLICATION.function ||
      app->data.AST_APPLICATION.function->tag != AST_APPLICATION) {
    return app;
  }

  Ast *root = audio_mir_application_root_function(app);
  size_t arg_count = audio_mir_application_flat_arg_count(app);
  Ast *flat = mir_arena_alloc(audio->arena, sizeof(Ast), __alignof__(Ast));
  Ast *args = arg_count ? mir_arena_alloc(audio->arena, sizeof(Ast) * arg_count,
                                          __alignof__(Ast))
                        : NULL;
  if (!flat || (arg_count && !args)) {
    return app;
  }

  *flat = *app;
  flat->data.AST_APPLICATION.function = root;
  flat->data.AST_APPLICATION.args = args;
  flat->data.AST_APPLICATION.len = arg_count;
  audio_mir_application_collect_flat_args(app, args, 0);
  return flat;
}

static const char *audio_mir_osc_node_ctor_name(const char *name) {
  if (!name) {
    return NULL;
  }
  if (strcmp(name, "sin_osc") == 0) {
    return "sin_node";
  }
  if (strcmp(name, "sq_osc") == 0) {
    return "sq_node";
  }
  if (strcmp(name, "saw_osc") == 0) {
    return "saw_node";
  }

  if (strcmp(name, "pm_osc") == 0) {
    return "pm_node";
  }
  return NULL;
}

static MirValueId audio_mir_num_lane(AudioCompileCtx *audio, Ast *origin,
                                     AudioValue value, int lane) {
  MirValueId lane_value = audio_mir_value_lane(value, lane);
  Type *lane_type = audio_mir_value_lane_type(value, lane);
  if (!lane_type || lane_type->kind != T_NUM) {
    lane_value = mir_primitive_cast(audio->kernel_builder,
                                    lane_type ? lane_type : &t_num, &t_num,
                                    origin, lane_value);
  }
  return lane_value;
}

static int audio_mir_max_lanes(const AudioValue *values, size_t len) {
  if (!values || len == 0) {
    return 0;
  }

  int lanes = 1;
  for (size_t i = 0; i < len; i++) {
    int value_lanes = audio_mir_value_lane_count(values[i]);
    if (value_lanes <= 0) {
      return 0;
    }
    if (value_lanes > lanes) {
      lanes = value_lanes;
    }
  }
  return lanes;
}

/* Lane-aware argument normalisation for numeric audio builtins.

   An audio value can be scalar (1 lane) or multi-channel (`lanes` channels,
   represented as a tuple/vec of per-lane MIR values). When a builtin is called
   with a mix (e.g. a stereo signal and a scalar frequency), the call must
   expand to one kernel invocation per output lane.

   `lane_expand_mask` selects which arguments drive expansion: if argument i is
   in the mask and has more lanes than the current lane count, the lane count
   grows to that argument's lanes. Arguments NOT in the mask are broadcast:
   every lane reuses lane 0 of that argument (e.g. a scalar `freq` is shared by
   all channels of a stereo `sin_osc`). Arguments IN the mask use their own
   per-lane value (`source_lane = lane`); non-masked use `source_lane = 0`.

   `forced_lanes` (>0) pins the lane count (used by callers that already know
   the channel count); otherwise it is derived from the expandable arguments.

   The result, per argument, is `AudioMirKernelArgLanes` -- an array of
   `lanes` MIR values, one per output lane. The emitter then loops over lanes,
   calling the kernel once per lane (each with its own state slot for stateful
   builtins). See `audio_mir_emit_kernel_call_lanes`. */
static bool audio_mir_normalize_num_kernel_args_masked(
    AudioCompileCtx *audio, Ast *origin, const AudioValue *values,
    AudioMirKernelArgLanes *args, size_t argc, uint64_t lane_expand_mask,
    int forced_lanes, int *out_lanes) {
  if (!audio || !origin || !values || !args || argc == 0 || !out_lanes) {
    return false;
  }

  int lanes = forced_lanes > 0 ? forced_lanes : 1;
  for (size_t i = 0; i < argc; i++) {
    int value_lanes = audio_mir_value_lane_count(values[i]);
    if (value_lanes <= 0) {
      return false;
    }
    if (!forced_lanes && (lane_expand_mask & AUDIO_ARG_MASK(i)) &&
        value_lanes > lanes) {
      lanes = value_lanes;
    }
  }
  if (lanes <= 0) {
    return false;
  }

  for (size_t i = 0; i < argc; i++) {
    MirValueId *lane_values = audio_mir_alloc_lane_values(audio, lanes);
    if (!lane_values) {
      return false;
    }

    for (int lane = 0; lane < lanes; lane++) {
      int source_lane = (lane_expand_mask & AUDIO_ARG_MASK(i)) ? lane : 0;
      lane_values[lane] =
          audio_mir_num_lane(audio, origin, values[i], source_lane);
      if (lane_values[lane] == MIR_NO_VALUE) {
        return false;
      }
    }

    args[i] = (AudioMirKernelArgLanes){
        .type = &t_num,
        .values = lane_values,
    };
  }

  *out_lanes = lanes;
  return true;
}

static bool audio_mir_normalize_num_kernel_args(AudioCompileCtx *audio,
                                                Ast *origin,
                                                const AudioValue *values,
                                                AudioMirKernelArgLanes *args,
                                                size_t argc, int *out_lanes) {
  return audio_mir_normalize_num_kernel_args_masked(
      audio, origin, values, args, argc, AUDIO_ARG_MASK_ALL(argc), 0,
      out_lanes);
}

static bool audio_mir_value_is_const_zero(AudioCompileCtx *audio,
                                          MirValueId value) {
  if (!audio || !audio->kernel_builder || !audio->kernel_builder->fn ||
      value == MIR_NO_VALUE) {
    return false;
  }

  for (int depth = 0; depth < 4; depth++) {
    MirInstr *instr =
        mir_function_find_def_instr(audio->kernel_builder->fn, value);
    if (!instr) {
      return false;
    }

    if (instr->kind == MIR_CONST) {
      switch (instr->data.const_value.kind) {
      case MIR_CONST_KIND_INT:
        return instr->data.const_value.as.int_value == 0;
      case MIR_CONST_KIND_UINT64:
        return instr->data.const_value.as.uint64_value == 0;
      case MIR_CONST_KIND_FLOAT:
        return instr->data.const_value.as.float_value == 0.0f;
      case MIR_CONST_KIND_DOUBLE:
        return instr->data.const_value.as.double_value == 0.0;
      default:
        return false;
      }
    }

    if (instr->kind == MIR_OP && instr->data.op.kind == MIR_OP_KIND_CAST &&
        instr->data.op.argc == 1) {
      value = instr->data.op.operands[0];
      continue;
    }

    return false;
  }

  return false;
}

static bool audio_mir_value_const_int(AudioCompileCtx *audio, MirValueId value,
                                      int *out_value) {
  if (!audio || !audio->kernel_builder || !audio->kernel_builder->fn ||
      value == MIR_NO_VALUE || !out_value) {
    return false;
  }

  for (int depth = 0; depth < 4; depth++) {
    MirInstr *instr =
        mir_function_find_def_instr(audio->kernel_builder->fn, value);
    if (!instr) {
      return false;
    }

    if (instr->kind == MIR_CONST) {
      switch (instr->data.const_value.kind) {
      case MIR_CONST_KIND_INT:
        *out_value = instr->data.const_value.as.int_value;
        return true;
      case MIR_CONST_KIND_UINT64:
        if (instr->data.const_value.as.uint64_value > (uint64_t)INT_MAX) {
          return false;
        }
        *out_value = (int)instr->data.const_value.as.uint64_value;
        return true;
      default:
        return false;
      }
    }

    if (instr->kind == MIR_OP && instr->data.op.kind == MIR_OP_KIND_CAST &&
        instr->data.op.argc == 1) {
      value = instr->data.op.operands[0];
      continue;
    }

    return false;
  }

  return false;
}

static bool audio_mir_value_const_double(AudioCompileCtx *audio,
                                         MirValueId value, double *out_value) {
  if (!audio || !audio->kernel_builder || !audio->kernel_builder->fn ||
      value == MIR_NO_VALUE || !out_value) {
    return false;
  }

  for (int depth = 0; depth < 4; depth++) {
    MirInstr *instr =
        mir_function_find_def_instr(audio->kernel_builder->fn, value);
    if (!instr) {
      return false;
    }

    if (instr->kind == MIR_CONST) {
      switch (instr->data.const_value.kind) {
      case MIR_CONST_KIND_INT:
        *out_value = (double)instr->data.const_value.as.int_value;
        return true;
      case MIR_CONST_KIND_UINT64:
        *out_value = (double)instr->data.const_value.as.uint64_value;
        return true;
      case MIR_CONST_KIND_FLOAT:
        *out_value = (double)instr->data.const_value.as.float_value;
        return true;
      case MIR_CONST_KIND_DOUBLE:
        *out_value = instr->data.const_value.as.double_value;
        return true;
      default:
        return false;
      }
    }

    if (instr->kind == MIR_OP && instr->data.op.kind == MIR_OP_KIND_CAST &&
        instr->data.op.argc == 1) {
      value = instr->data.op.operands[0];
      continue;
    }

    return false;
  }

  return false;
}

static AudioValue audio_mir_binary_signal_op(AudioCompileCtx *audio, Ast *app,
                                             MirPrimitiveOp op,
                                             Type *result_type) {
  if (app->tag != AST_APPLICATION || app->data.AST_APPLICATION.len != 2 ||
      !result_type) {
    return AUDIO_VALUE_NULL;
  }

  AudioValue values[] = {
      audio_mir_expr(audio, app->data.AST_APPLICATION.args),
      audio_mir_expr(audio, app->data.AST_APPLICATION.args + 1),
  };
  AudioMirKernelArgLanes args[2];
  int lanes = 0;
  if (!audio_mir_normalize_num_kernel_args(audio, app, values, args, 2,
                                           &lanes)) {
    return AUDIO_VALUE_NULL;
  }

  MirValueId *results = audio_mir_alloc_lane_values(audio, lanes);
  if (!results) {
    return AUDIO_VALUE_NULL;
  }

  for (int lane = 0; lane < lanes; lane++) {
    MirValueId operands[] = {args[0].values[lane], args[1].values[lane]};
    results[lane] =
        mir_primitive_instr(audio->kernel_builder, op, result_type, app,
                            operands, sizeof(operands) / sizeof(operands[0]));
    if (results[lane] == MIR_NO_VALUE) {
      return AUDIO_VALUE_NULL;
    }
  }

  return audio_mir_multi_value_typed(audio, app, app->type, result_type,
                                     results, lanes);
}

static AudioValue sum_signals(AudioCompileCtx *audio, Ast *app) {
  return audio_mir_binary_signal_op(audio, app, MIR_OP_FADD, &t_num);
}

static AudioValue sub_signals(AudioCompileCtx *audio, Ast *app) {
  return audio_mir_binary_signal_op(audio, app, MIR_OP_FSUB, &t_num);
}

static AudioValue mul_signals(AudioCompileCtx *audio, Ast *app) {
  return audio_mir_binary_signal_op(audio, app, MIR_OP_FMUL, &t_num);
}

static AudioValue div_signals(AudioCompileCtx *audio, Ast *app) {
  return audio_mir_binary_signal_op(audio, app, MIR_OP_FDIV, &t_num);
}

static AudioValue mod_signals(AudioCompileCtx *audio, Ast *app) {
  return audio_mir_binary_signal_op(audio, app, MIR_OP_FMOD, &t_num);
}

static AudioValue gte_signals(AudioCompileCtx *audio, Ast *app) {
  return audio_mir_binary_signal_op(audio, app, MIR_OP_FGTE, &t_bool);
}

static AudioValue gt_signals(AudioCompileCtx *audio, Ast *app) {
  return audio_mir_binary_signal_op(audio, app, MIR_OP_FGT, &t_bool);
}

static AudioValue lte_signals(AudioCompileCtx *audio, Ast *app) {
  return audio_mir_binary_signal_op(audio, app, MIR_OP_FLTE, &t_bool);
}

static AudioValue lt_signals(AudioCompileCtx *audio, Ast *app) {
  return audio_mir_binary_signal_op(audio, app, MIR_OP_FLT, &t_bool);
}

static Type *audio_mir_fn_arg_type(Type *fn_type, size_t index) {
  Type *cursor = fn_type;
  for (size_t i = 0; cursor && cursor->kind == T_FN;
       i++, cursor = cursor->data.T_FN.to) {
    if (i == index) {
      return cursor->data.T_FN.from;
    }
  }
  return NULL;
}

static Type *audio_mir_application_result_type(Ast *app, Type *fn_type) {
  if (app && app->type) {
    return app->type;
  }

  Type *cursor = fn_type;
  size_t argc = app ? app->data.AST_APPLICATION.len : 0;
  for (size_t i = 0; i < argc && cursor && cursor->kind == T_FN; i++) {
    cursor = cursor->data.T_FN.to;
  }
  return cursor ? cursor : &t_void;
}

static MirValueId audio_mir_lane_as_formal(AudioCompileCtx *audio, Ast *origin,
                                           AudioValue value, int lane,
                                           Type *formal) {
  MirValueId lane_value = audio_mir_value_lane(value, lane);
  Type *lane_type = audio_mir_value_lane_type(value, lane);
  if (lane_value == MIR_NO_VALUE || !formal || !lane_type ||
      types_equal(formal, lane_type) || !audio_mir_is_primitive_type(formal) ||
      !audio_mir_is_primitive_type(lane_type)) {
    return lane_value;
  }

  return mir_primitive_cast(audio->kernel_builder, lane_type, formal, origin,
                            lane_value);
}

static AudioValue audio_mir_call_application(AudioCompileCtx *audio, Ast *app) {
  if (app->tag != AST_APPLICATION || !app->data.AST_APPLICATION.function ||
      !app->data.AST_APPLICATION.function->type) {
    return AUDIO_VALUE_NULL;
  }

  MirBuilder *b = audio->kernel_builder;
  Type *callee_type = app->data.AST_APPLICATION.function->type;
  if (!callee_type || callee_type->kind != T_FN) {
    return audio_mir_mir_expr(audio, app);
  }

  MirValueId callee =
      mir_expr(b, app->data.AST_APPLICATION.function, audio->mir_ctx);
  if (callee == MIR_NO_VALUE) {
    return AUDIO_VALUE_NULL;
  }

  size_t argc = audio_mir_application_value_arg_count(app);
  AudioValue *args =
      argc ? mir_arena_alloc(audio->arena, sizeof(AudioValue) * argc,
                             __alignof__(AudioValue))
           : NULL;
  if (argc && !args) {
    return AUDIO_VALUE_NULL;
  }

  int lanes = 1;
  for (size_t i = 0; i < argc; i++) {
    args[i] = audio_mir_expr(audio, app->data.AST_APPLICATION.args + i);
    int arg_lanes = audio_mir_value_lane_count(args[i]);
    if (arg_lanes <= 0) {
      return AUDIO_VALUE_NULL;
    }
    if (arg_lanes > lanes) {
      lanes = arg_lanes;
    }
  }

  Type *result_type = audio_mir_application_result_type(app, callee_type);
  MirValueId *results =
      lanes > 1 ? audio_mir_alloc_lane_values(audio, lanes) : NULL;
  if (lanes > 1 && !results) {
    return AUDIO_VALUE_NULL;
  }

  for (int lane = 0; lane < lanes; lane++) {
    MirValueId call_args[argc ? argc : 1];

    for (size_t i = 0; i < argc; i++) {
      call_args[i] = audio_mir_lane_as_formal(
          audio, app->data.AST_APPLICATION.args + i, args[i], lane,
          audio_mir_fn_arg_type(callee_type, i));
      if (call_args[i] == MIR_NO_VALUE) {
        return AUDIO_VALUE_NULL;
      }
    }

    MirValueId result = mir_call_value(b, result_type, app, callee, callee_type,
                                       call_args, argc);
    if (result == MIR_NO_VALUE) {
      return AUDIO_VALUE_NULL;
    }
    if (lanes == 1) {
      return audio_mir_value(result_type, result, 1);
    }
    results[lane] = result;
  }

  return audio_mir_multi_value(audio, app, app->type, results, lanes);
}

static MirValueId audio_mir_state_base_arg(AudioCompileCtx *audio,
                                           Ast *origin) {
  if (audio->state_param == MIR_NO_VALUE) {
    return mir_const_undef(audio->kernel_builder, audio->ptr_double_type,
                           origin);
  }
  return mir_primitive_cast(audio->kernel_builder, audio->ptr_char_type,
                            audio->ptr_double_type, origin, audio->state_param);
}

/* Central builder for a builtin kernel call, expanded across lanes.

   For each output lane this emits:
     1. A state pointer -- for stateful builtins (`state_name != NULL`) a fresh
        state slot is reserved per lane (`audio_mir_reserve_state_slot` records
        an offset into the synth's per-node state block, sized by
        `state_size`/`state_align`); stateless builtins share one base ptr.
     2. A `mir_call_value` to the extern C kernel (`kernel_symbol`) with args
        `[state_ptr, spf, <per-lane user args>]`, producing one `double` sample.

   The kernel extern is added to the shared MIR program
   (`audio_mir_extern_ref` -> `mir_program_add_extern_function`) and linked at
   JIT time from `osc_kernels.bc`; its `always_inline` body is inlined into the
   synth's kernel/frame functions by the LLVM optimiser, so there is no
   per-frame call overhead. The DSP itself is never recompiled per use -- only
   this glue (state slot + extern call) is generated.

   Multi-lane results are assembled into a tuple (`audio_mir_multi_value`) so a
   stereo synth returns `(sample_l, sample_r)`; the frame adapter then scatters
   the lanes into the interleaved/plane output buffer. */
static AudioValue audio_mir_emit_kernel_call_lanes(
    AudioCompileCtx *audio, Ast *origin, const char *kernel_symbol,
    const char *state_name, size_t state_size, size_t state_align, int lanes,
    const AudioMirKernelArgLanes *args, size_t argc) {
  MirBuilder *b = audio->kernel_builder;
  MirValueId *samples =
      lanes > 1 ? audio_mir_alloc_lane_values(audio, lanes) : NULL;
  if (lanes > 1 && !samples) {
    return AUDIO_VALUE_NULL;
  }

  size_t params_len = argc + 2;
  Type **params = mir_arena_alloc(audio->arena, sizeof(Type *) * params_len,
                                  __alignof__(Type *));
  if (!params) {
    return AUDIO_VALUE_NULL;
  }
  params[0] = audio->ptr_double_type;
  params[1] = &t_num;
  for (size_t i = 0; i < argc; i++) {
    params[i + 2] = args[i].type ? args[i].type : &t_num;
  }

  Type *kernel_type =
      audio_mir_fn_type(audio->arena, params, params_len, &t_num);
  MirValueId kernel_fn =
      audio_mir_extern_ref(b, kernel_symbol, kernel_type, origin);

  /* Stateless builtins (state_name == NULL) share one base state pointer;
     stateful ones reserve a fresh slot per lane. */
  MirValueId shared_state = MIR_NO_VALUE;
  if (!state_name) {
    shared_state = audio_mir_state_base_arg(audio, origin);
  }

  for (int lane = 0; lane < lanes; lane++) {
    MirValueId state_ptr;
    if (state_name) {
      const char *slot_name =
          lanes > 1 ? mir_arena_printf(audio->arena, "%s.%d", state_name, lane)
                    : state_name;
      AudioStateSlot *slot = audio_mir_reserve_state_slot(
          audio, &t_num, state_size, state_align, slot_name);
      state_ptr = audio_mir_state_slot_ptr(audio, b, origin, audio->state_param,
                                           slot->offset, &t_num);
    } else {
      state_ptr = shared_state;
    }

    MirValueId call_args[params_len];
    call_args[0] = state_ptr;
    call_args[1] = audio->spf_param;
    for (size_t i = 0; i < argc; i++) {
      call_args[i + 2] = args[i].values[lane];
    }

    MirValueId sample = mir_call_value(b, &t_num, origin, kernel_fn,
                                       kernel_type, call_args, params_len);
    if (sample == MIR_NO_VALUE) {
      return AUDIO_VALUE_NULL;
    }
    if (lanes == 1) {
      return audio_mir_value(&t_num, sample, 1);
    }
    samples[lane] = sample;
  }

  return audio_mir_multi_value(audio, origin, origin->type, samples, lanes);
}

static AudioValue audio_mir_emit_stateless_kernel_call_lanes(
    AudioCompileCtx *audio, Ast *origin, const char *kernel_symbol, int lanes,
    const AudioMirKernelArgLanes *args, size_t argc) {
  return audio_mir_emit_kernel_call_lanes(audio, origin, kernel_symbol, NULL, 0,
                                          0, lanes, args, argc);
}

static AudioValue audio_mir_emit_num_state_kernel_masked(
    AudioCompileCtx *audio, Ast *origin, const char *kernel_symbol,
    const char *state_name, size_t state_size, size_t state_align,
    const AudioValue *values, size_t argc, uint64_t lane_expand_mask);

static AudioValue audio_mir_emit_num_stateless_kernel_masked(
    AudioCompileCtx *audio, Ast *origin, const char *kernel_symbol,
    const AudioValue *values, size_t argc, uint64_t lane_expand_mask);

static AudioValue audio_mir_emit_num_state_kernel_masked(
    AudioCompileCtx *audio, Ast *origin, const char *kernel_symbol,
    const char *state_name, size_t state_size, size_t state_align,
    const AudioValue *values, size_t argc, uint64_t lane_expand_mask) {
  AudioMirKernelArgLanes *args =
      mir_arena_alloc(audio->arena, sizeof(AudioMirKernelArgLanes) * argc,
                      __alignof__(AudioMirKernelArgLanes));
  int lanes = 0;
  if (!args ||
      !audio_mir_normalize_num_kernel_args_masked(
          audio, origin, values, args, argc, lane_expand_mask, 0, &lanes)) {
    return AUDIO_VALUE_NULL;
  }

  return audio_mir_emit_kernel_call_lanes(audio, origin, kernel_symbol,
                                          state_name, state_size, state_align,
                                          lanes, args, argc);
}

static AudioValue audio_mir_emit_num_stateless_kernel_masked(
    AudioCompileCtx *audio, Ast *origin, const char *kernel_symbol,
    const AudioValue *values, size_t argc, uint64_t lane_expand_mask) {
  AudioMirKernelArgLanes *args =
      mir_arena_alloc(audio->arena, sizeof(AudioMirKernelArgLanes) * argc,
                      __alignof__(AudioMirKernelArgLanes));
  int lanes = 0;
  if (!args ||
      !audio_mir_normalize_num_kernel_args_masked(
          audio, origin, values, args, argc, lane_expand_mask, 0, &lanes)) {
    return AUDIO_VALUE_NULL;
  }

  return audio_mir_emit_stateless_kernel_call_lanes(
      audio, origin, kernel_symbol, lanes, args, argc);
}

static AudioValue multichannel_operator(AudioCompileCtx *audio, Ast *app) {
  if (!audio || !app || app->tag != AST_APPLICATION) {
    return AUDIO_VALUE_NULL;
  }

  Ast *arg = app->data.AST_APPLICATION.args;

  /* `~ array_expr`: turn a compile-time-sized array into a multi-channel value
     (one lane per element). The array is an array-view value `{size, offset,
     data_ptr}`; load each element `data_ptr[offset + i]` into a lane so the
     result can be passed to scalar synth params (e.g. `saw_osc` freq) and
      expand them to N channels. */
  if (arg && arg->tag != AST_LIST && arg->tag != AST_ARRAY) {
    /* The lane count must be known at lowering time. Derive it from the AST
       (array literal / array_fill / array_fill_const carry a static size)
       rather than extracting the runtime tuple field, which the const-int
       resolver can't see through an MIR_EXTRACT. */
    int len = audio_mir_expr_array_size(audio, arg);
    if (len <= 0) {
      return AUDIO_VALUE_NULL;
    }

    AudioValue array = audio_mir_expr(audio, arg);
    if (!audio_mir_value_is_valid(array) || array.value == MIR_NO_VALUE ||
        !is_array_type(array.type ? array.type : arg->type)) {
      return AUDIO_VALUE_NULL;
    }

    Type *element_type =
        audio_mir_array_element_type(array.type ? array.type : arg->type);
    if (!element_type) {
      return AUDIO_VALUE_NULL;
    }
    Type *ptr_type = audio_mir_ptr_to(audio->arena, element_type);

    MirValueId *elements = audio_mir_alloc_lane_values(audio, len);
    if (!elements) {
      return AUDIO_VALUE_NULL;
    }
    MirValueId base_offset =
        mir_tuple_get(audio->kernel_builder, &t_int, arg, array.value, 1);
    MirValueId data_ptr =
        mir_tuple_get(audio->kernel_builder, ptr_type, arg, array.value, 2);
    for (int i = 0; i < len; i++) {
      MirValueId idx = mir_const_int(audio->kernel_builder, &t_int, arg, i);
      MirValueId elem_index =
          mir_iadd(audio->kernel_builder, &t_int, arg, base_offset, idx);
      MirValueId elem_ptr = mir_ptr_offset(audio->kernel_builder, ptr_type, arg,
                                           data_ptr, elem_index);
      elements[i] =
          mir_ptr_load(audio->kernel_builder, element_type, arg, elem_ptr);
      if (elements[i] == MIR_NO_VALUE) {
        return AUDIO_VALUE_NULL;
      }
    }
    return audio_mir_multi_value(audio, app, app->type, elements, len);
  }

  /* `~ [e0, e1, ...]` / `~ (e0; e1; ...)`: list/array of expressions, one lane
     per element. */
  if (!arg || (arg->tag != AST_LIST && arg->tag != AST_ARRAY)) {
    return AUDIO_VALUE_NULL;
  }

  int len = arg->data.AST_LIST.len;
  if (len <= 0) {
    return AUDIO_VALUE_NULL;
  }

  MirValueId *elements = audio_mir_alloc_lane_values(audio, len);
  if (!elements) {
    return AUDIO_VALUE_NULL;
  }

  for (int i = 0; i < len; i++) {
    AudioValue expr = audio_mir_expr(audio, arg->data.AST_LIST.items + i);
    if (audio_mir_value_lane_count(expr) != 1 || expr.value == MIR_NO_VALUE) {
      return AUDIO_VALUE_NULL;
    }
    elements[i] = expr.value;
  }

  return audio_mir_multi_value(audio, app, app->type, elements, len);
}

static AudioValue audio_builtin_emit_num_state(const AudioBuiltin *builtin,
                                               AudioCompileCtx *audio,
                                               Ast *origin, AudioValue *args,
                                               size_t argc);
static AudioValue audio_builtin_emit_mixadd(const AudioBuiltin *builtin,
                                            AudioCompileCtx *audio, Ast *origin,
                                            AudioValue *args, size_t argc);
static AudioValue audio_builtin_emit_feedback_net(const AudioBuiltin *builtin,
                                                  AudioCompileCtx *audio,
                                                  Ast *origin, AudioValue *args,
                                                  size_t argc);
static AudioValue audio_builtin_emit_delay_proc(const AudioBuiltin *builtin,
                                                AudioCompileCtx *audio,
                                                Ast *origin, AudioValue *args,
                                                size_t argc);
static AudioValue audio_builtin_emit_pitchshift(const AudioBuiltin *builtin,
                                                AudioCompileCtx *audio,
                                                Ast *origin, AudioValue *args,
                                                size_t argc);
static AudioValue audio_builtin_emit_limiter(const AudioBuiltin *builtin,
                                             AudioCompileCtx *audio,
                                             Ast *origin, AudioValue *args,
                                             size_t argc);
static AudioValue audio_builtin_emit_num_stateless(const AudioBuiltin *builtin,
                                                   AudioCompileCtx *audio,
                                                   Ast *origin,
                                                   AudioValue *args,
                                                   size_t argc);
static AudioValue audio_builtin_emit_trig(const AudioBuiltin *builtin,
                                          AudioCompileCtx *audio, Ast *origin,
                                          AudioValue *args, size_t argc);

static AudioValue audio_builtin_emit_trig_retrig(const AudioBuiltin *builtin,
                                                 AudioCompileCtx *audio,
                                                 Ast *origin, AudioValue *args,
                                                 size_t argc);
static AudioValue audio_builtin_emit_kill_on_end(const AudioBuiltin *builtin,
                                                 AudioCompileCtx *audio,
                                                 Ast *origin, AudioValue *args,
                                                 size_t argc);
static AudioValue audio_builtin_emit_tabread(const AudioBuiltin *builtin,
                                             AudioCompileCtx *audio,
                                             Ast *origin, AudioValue *args,
                                             size_t argc);
static AudioValue audio_builtin_emit_tabread_samp(const AudioBuiltin *builtin,
                                                  AudioCompileCtx *audio,
                                                  Ast *origin, AudioValue *args,
                                                  size_t argc);
static AudioValue emit_resonator_bank(const AudioBuiltin *builtin,
                                     AudioCompileCtx *audio, Ast *origin,
                                     AudioValue *args, size_t argc);
static AudioValue emit_sf_play(const AudioBuiltin *builtin,
                               AudioCompileCtx *audio, Ast *origin,
                               AudioValue *args, size_t argc);

static AudioValue audio_builtin_emit_bufplay(const AudioBuiltin *builtin,
                                             AudioCompileCtx *audio,
                                             Ast *origin, AudioValue *args,
                                             size_t argc);
static AudioValue audio_builtin_emit_mbufplay(const AudioBuiltin *builtin,
                                              AudioCompileCtx *audio,
                                              Ast *origin, AudioValue *args,
                                              size_t argc);
static AudioValue audio_builtin_emit_delay_line(const AudioBuiltin *builtin,
                                                AudioCompileCtx *audio,
                                                Ast *origin, AudioValue *args,
                                                size_t argc);
static AudioValue audio_builtin_emit_delay(const AudioBuiltin *builtin,
                                           AudioCompileCtx *audio, Ast *origin,
                                           AudioValue *args, size_t argc);
static AudioValue audio_builtin_emit_array_trigger(const AudioBuiltin *builtin,
                                                   AudioCompileCtx *audio,
                                                   Ast *origin,
                                                   AudioValue *args,
                                                   size_t argc);
static AudioValue emit_array_controls(const AudioBuiltin *builtin,
                                      AudioCompileCtx *audio, Ast *origin,
                                      AudioValue *args, size_t argc);
static AudioValue audio_builtin_emit_list_env(const AudioBuiltin *builtin,
                                              AudioCompileCtx *audio,
                                              Ast *origin, AudioValue *args,
                                              size_t argc);
static AudioValue audio_builtin_emit_adsr_array(const AudioBuiltin *builtin,
                                                AudioCompileCtx *audio,
                                                Ast *origin, AudioValue *args,
                                                size_t argc);
static AudioValue audio_builtin_emit_grains(const AudioBuiltin *builtin,
                                            AudioCompileCtx *audio, Ast *origin,
                                            AudioValue *args, size_t argc);
static AudioValue audio_builtin_emit_grains_env(const AudioBuiltin *builtin,
                                                AudioCompileCtx *audio,
                                                Ast *origin, AudioValue *args,
                                                size_t argc);
static AudioValue audio_builtin_emit_array_of_buf(const AudioBuiltin *builtin,
                                                  AudioCompileCtx *audio,
                                                  Ast *origin, AudioValue *args,
                                                  size_t argc);
static AudioValue audio_builtin_emit_bufsize(const AudioBuiltin *builtin,
                                             AudioCompileCtx *audio,
                                             Ast *origin, AudioValue *args,
                                             size_t argc);
static AudioValue audio_builtin_emit_mix(const AudioBuiltin *builtin,
                                         AudioCompileCtx *audio, Ast *origin,
                                         AudioValue *args, size_t argc);
static AudioValue audio_builtin_emit_sum(const AudioBuiltin *builtin,
                                         AudioCompileCtx *audio, Ast *origin,
                                         AudioValue *args, size_t argc);
static AudioValue audio_builtin_emit_splay(const AudioBuiltin *builtin,
                                           AudioCompileCtx *audio, Ast *origin,
                                           AudioValue *args, size_t argc);
static AudioValue audio_builtin_emit_pan(const AudioBuiltin *builtin,
                                         AudioCompileCtx *audio, Ast *origin,
                                         AudioValue *args, size_t argc);

static const size_t audio_builtin_pm_osc_arg_order[] = {1, 0, 2};

/* Registry of all audio builtins. Each entry maps a source-level name to its
   C kernel symbol, emit hook, and state layout. The compiler resolves a call
   to `name` by looking it up here and dispatching to `emit`. See the
   `AudioBuiltin` struct above for field semantics and the file header for the
   full pipeline. */
static const AudioBuiltin audio_builtins[] = {
    {.name = "sin_osc",
     .source_argc = 1,
     .kernel_symbol = "ylc_audio_sin_osc_kernel",
     .emit = audio_builtin_emit_num_state,
     .state_size = sizeof(SinOscState),
     .state_align = __alignof__(SinOscState),
     .state_name = "sin_osc.state",
     .lane_expand_mask = AUDIO_ARG_MASK(0),
     .arg_order = NULL,
     .kernel_argc = 0},

    {.name = "fm_op",
     .source_argc = 2,
     .kernel_symbol = "ylc_audio_fm_op_kernel",
     .emit = audio_builtin_emit_num_state,
     .state_size = sizeof(FmOpState),
     .state_align = __alignof__(FmOpState),
     .state_name = "fm_op.state",
     .lane_expand_mask = AUDIO_ARG_MASK(0) | AUDIO_ARG_MASK(1),
     .arg_order = NULL,
     .kernel_argc = 2},

    {.name = "zero_xing_freq",
     .source_argc = 1,
     .kernel_symbol = "ylc_audio_zero_xing_freq_kernel",
     .emit = audio_builtin_emit_num_state,
     .state_size = sizeof(ZeroCrossingState),
     .state_align = __alignof__(ZeroCrossingState),
     .state_name = "zero_xing_freq.state",
     .lane_expand_mask = AUDIO_ARG_MASK(0),
     .arg_order = NULL,
     .kernel_argc = 0},

    {.name = "sq_osc",
     .source_argc = 1,
     .kernel_symbol = "ylc_audio_sq_osc_kernel",
     .emit = audio_builtin_emit_num_state,
     .state_size = sizeof(SqOscState),
     .state_align = __alignof__(SqOscState),
     .state_name = "sq_osc.state",
     .lane_expand_mask = AUDIO_ARG_MASK(0),
     .arg_order = NULL,
     .kernel_argc = 0},

    {.name = "saw_osc",
     .source_argc = 1,
     .kernel_symbol = "ylc_audio_saw_osc_kernel",
     .emit = audio_builtin_emit_num_state,
     .state_size = sizeof(SawOscState),
     .state_align = __alignof__(SawOscState),
     .state_name = "saw_osc.state",
     .lane_expand_mask = AUDIO_ARG_MASK(0),
     .arg_order = NULL,
     .kernel_argc = 0},

    {.name = "fir8",
     .source_argc = 2,
     .kernel_symbol = "ylc_audio_fir8_kernel",
     .emit = audio_builtin_emit_num_state,
     .state_size = sizeof(Fir8State),
     .state_align = __alignof__(Fir8State),
     .state_name = "fir8.state",
     .lane_expand_mask = AUDIO_ARG_MASK(0) | AUDIO_ARG_MASK(1),
     .kernel_argc = 2},

    {.name = "ks_osc",
     .source_argc = 3,
     .kernel_symbol = "ylc_audio_ks_osc_kernel",
     .emit = audio_builtin_emit_num_state,
     .state_size = sizeof(KsOscState),
     .state_align = __alignof__(KsOscState),
     .state_name = "ks_osc.state",
     .lane_expand_mask =
         AUDIO_ARG_MASK(0) | AUDIO_ARG_MASK(1) | AUDIO_ARG_MASK(2),
     .arg_order = NULL,
     .kernel_argc = 3},

    {.name = "ks_ladder",
     .source_argc = 4,
     .kernel_symbol = "ylc_audio_ks_ladder_kernel",
     .emit = audio_builtin_emit_num_state,
     .state_size = sizeof(KsLadderState),
     .state_align = __alignof__(KsLadderState),
     .state_name = "ks_ladder.state",
     .lane_expand_mask = AUDIO_ARG_MASK(0) | AUDIO_ARG_MASK(1) |
                         AUDIO_ARG_MASK(2) | AUDIO_ARG_MASK(3),
     .arg_order = NULL,
     .kernel_argc = 4},

    {.name = "scream_filter",
     .source_argc = 5,
     .kernel_symbol = "ylc_audio_scream_filter_kernel",
     .emit = audio_builtin_emit_num_state,
     .state_size = sizeof(ScreamState),
     .state_align = __alignof__(ScreamState),
     .state_name = "scream_filter.state",
     .lane_expand_mask = AUDIO_ARG_MASK(0) | AUDIO_ARG_MASK(1) |
                         AUDIO_ARG_MASK(2) | AUDIO_ARG_MASK(3) |
                         AUDIO_ARG_MASK(4),
     .arg_order = NULL,
     .kernel_argc = 5},

    {.name = "adaa_tanh",
     .source_argc = 1,
     .kernel_symbol = "ylc_audio_adaa_tanh_kernel",
     .emit = audio_builtin_emit_num_state,
     .state_size = sizeof(AdaaTanhState),
     .state_align = __alignof__(AdaaTanhState),
     .state_name = "adaa_tanh.state",
     .lane_expand_mask = AUDIO_ARG_MASK(0),
     .arg_order = NULL,
     .kernel_argc = 1},

    {.name = "ks_sub",
     .source_argc = 1,
     .kernel_symbol = "ylc_audio_ks_sub_kernel",
     .emit = audio_builtin_emit_num_state,
     .state_size = sizeof(KsOscState),
     .state_align = __alignof__(KsOscState),
     .state_name = "ks_sub.state",
     .lane_expand_mask = AUDIO_ARG_MASK(0),
     .arg_order = NULL,
     .kernel_argc = 1},

    {.name = "phasor_sinc",
     .source_argc = 2,
     .kernel_symbol = "ylc_audio_phasor_retrig_kernel",
     .emit = audio_builtin_emit_num_state,
     .state_size = sizeof(PhasorState),
     .state_align = __alignof__(PhasorState),
     .state_name = "phasor.state",
     .lane_expand_mask = AUDIO_ARG_MASK(0),
     .arg_order = NULL,
     .kernel_argc = 2},

    {.name = "phasor",
     .source_argc = 1,
     .kernel_symbol = "ylc_audio_phasor_kernel",
     .emit = audio_builtin_emit_num_state,
     .state_size = sizeof(PhasorState),
     .state_align = __alignof__(PhasorState),
     .state_name = "phasor.state",
     .lane_expand_mask = AUDIO_ARG_MASK(0),
     .arg_order = NULL,
     .kernel_argc = 0},

    {.name = "sweep",
     .source_argc = 2,
     .kernel_symbol = "ylc_audio_sweep_kernel",
     .emit = audio_builtin_emit_num_state,
     .state_size = sizeof(SweepState),
     .state_align = __alignof__(SweepState),
     .state_name = "sweep.state",
     .lane_expand_mask = AUDIO_ARG_MASK(0) | AUDIO_ARG_MASK(1),
     .arg_order = NULL,
     .kernel_argc = 0},

    {.name = "freq_shift",
     .source_argc = 3,
     .kernel_symbol = "ylc_audio_freq_shift_kernel",
     .emit = audio_builtin_emit_num_state,
     .state_size = sizeof(FreqShiftState),
     .state_align = __alignof__(FreqShiftState),
     .state_name = "freq_shift.state",
     .lane_expand_mask =
         AUDIO_ARG_MASK(0) | AUDIO_ARG_MASK(1) | AUDIO_ARG_MASK(2),
     .arg_order = NULL,
     .kernel_argc = 0},

    {.name = "rand_trig",
     .source_argc = 3,
     .kernel_symbol = "ylc_audio_rand_trig_kernel",
     .emit = audio_builtin_emit_num_state,
     .state_size = sizeof(RandTrigState),
     .state_align = __alignof__(RandTrigState),
     .state_name = "rand_trig.state",
     .lane_expand_mask =
         AUDIO_ARG_MASK(0) | AUDIO_ARG_MASK(1) | AUDIO_ARG_MASK(2),
     .arg_order = NULL,
     .kernel_argc = 0},

    {.name = "rrand",
     .source_argc = 2,
     .kernel_symbol = "ylc_audio_rand_range_kernel",
     .emit = audio_builtin_emit_num_state,
     .state_size = sizeof(RandRangeState),
     .state_align = __alignof__(RandRangeState),
     .state_name = "rrand.state",
     .lane_expand_mask = 0,
     .arg_order = NULL,
     .kernel_argc = 0},

    // The optional RAVE library owns inference and advances once per stereo pair.
    {.name = "rave_stream",
     .source_argc = 7,
     .kernel_symbol = "ylc_rave_kernel",
     .emit = audio_builtin_emit_num_stateless,
     .lane_expand_mask = AUDIO_ARG_MASK(6)},

    {.name = "fold2",
     .source_argc = 2,
     .kernel_symbol = "ylc_audio_fold2_kernel",
     .emit = audio_builtin_emit_num_stateless,
     .state_size = 0,
     .state_align = 0,
     .state_name = NULL,
     .lane_expand_mask = AUDIO_ARG_MASK(0) | AUDIO_ARG_MASK(1),
     .arg_order = NULL,
     .kernel_argc = 0},

    {.name = "trig_sinc",
     .source_argc = 2,
     .kernel_symbol = NULL,
     .emit = audio_builtin_emit_trig_retrig,
     .state_size = 0,
     .state_align = 0,
     .state_name = "trig",
     .lane_expand_mask = AUDIO_ARG_MASK(0),
     .arg_order = NULL,
     .kernel_argc = 2},

    {.name = "trig",
     .source_argc = 1,
     .kernel_symbol = NULL,
     .emit = audio_builtin_emit_trig,
     .state_size = 0,
     .state_align = 0,
     .state_name = NULL,
     .lane_expand_mask = AUDIO_ARG_MASK(0),
     .arg_order = NULL,
     .kernel_argc = 0},

    {.name = "changed",
     .source_argc = 1,
     .kernel_symbol = "ylc_audio_changed_kernel",
     .emit = audio_builtin_emit_num_state,
     .state_size = sizeof(ChangedState),
     .state_align = __alignof__(ChangedState),
     .state_name = "changed.state",
     .lane_expand_mask = AUDIO_ARG_MASK(0),
     .arg_order = NULL,
     .kernel_argc = 0},

    {.name = "change_up",
     .source_argc = 1,
     .kernel_symbol = "ylc_audio_change_up_kernel",
     .emit = audio_builtin_emit_num_state,
     .state_size = sizeof(ChangeUpState),
     .state_align = __alignof__(ChangeUpState),
     .state_name = "change_up.state",
     .lane_expand_mask = AUDIO_ARG_MASK(0),
     .arg_order = NULL,
     .kernel_argc = 0},

    {.name = "kill_on_end",
     .source_argc = 1,
     .kernel_symbol = "ylc_audio_kill_on_end_kernel",
     .emit = audio_builtin_emit_kill_on_end,
     .state_size = sizeof(KillOnEndState),
     .state_align = __alignof__(KillOnEndState),
     .state_name = "kill_on_end.state",
     .lane_expand_mask = AUDIO_ARG_MASK(0),
     .arg_order = NULL,
     .kernel_argc = 0},

#define BIQUAD(filter, argc)                                                   \
  {.name = #filter "_tick",                                                    \
   .source_argc = argc,                                                        \
   .kernel_symbol = "ylc_audio_" #filter "_kernel",                            \
   .emit = audio_builtin_emit_num_state,                                       \
   .state_size = sizeof(BiquadState),                                          \
   .state_align = __alignof__(BiquadState),                                    \
   .state_name = #filter ".state",                                             \
   .lane_expand_mask = AUDIO_ARG_MASK_ALL(argc)}
    BIQUAD(lpf, 3),
    BIQUAD(hpf, 3),
    BIQUAD(bpf, 3),
    BIQUAD(notch, 3),
    BIQUAD(lowshelf, 4),
    BIQUAD(highshelf, 4),
    BIQUAD(peak, 4),
    BIQUAD(allpass2, 3),
#undef BIQUAD

    {.name = "decay",
     .source_argc = 2,
     .kernel_symbol = "ylc_audio_decay_kernel",
     .emit = audio_builtin_emit_num_state,
     .state_size = sizeof(DecayState),
     .state_align = __alignof__(DecayState),
     .state_name = "decay.state",
     .lane_expand_mask = AUDIO_ARG_MASK(0) | AUDIO_ARG_MASK(1),
     .arg_order = NULL,
     .kernel_argc = 0},

    {.name = "rect",
     .source_argc = 2,
     .kernel_symbol = "ylc_audio_rect_kernel",
     .emit = audio_builtin_emit_num_state,
     .state_size = sizeof(RectState),
     .state_align = __alignof__(RectState),
     .state_name = "rect.state",
     .lane_expand_mask = AUDIO_ARG_MASK(0) | AUDIO_ARG_MASK(1),
     .arg_order = NULL,
     .kernel_argc = 0},

    {.name = "lag",
     .source_argc = 2,
     .kernel_symbol = "ylc_audio_lag_kernel",
     .emit = audio_builtin_emit_num_state,
     .state_size = sizeof(LagState),
     .state_align = __alignof__(LagState),
     .state_name = "lag.state",
     .lane_expand_mask = AUDIO_ARG_MASK(0) | AUDIO_ARG_MASK(1),
     .arg_order = NULL,
     .kernel_argc = 0},

    {.name = "delay",
     .source_argc = 3,
     .kernel_symbol = "ylc_audio_delay_kernel",
     .emit = audio_builtin_emit_delay,
     .state_size = 0,
     .state_align = 8,
     .state_name = "delay.state",
     .lane_expand_mask = AUDIO_ARG_MASK(0) | AUDIO_ARG_MASK(2),
     .arg_order = NULL,
     .kernel_argc = 0},

    {.name = "comb",
     .source_argc = 4,
     .kernel_symbol = "ylc_audio_comb_kernel",
     .emit = audio_builtin_emit_delay_line,
     .state_size = 0,
     .state_align = 8,
     .state_name = "comb.state",
     .lane_expand_mask =
         AUDIO_ARG_MASK(0) | AUDIO_ARG_MASK(2) | AUDIO_ARG_MASK(3),
     .arg_order = NULL,
     .kernel_argc = 0},

    {.name = "dl_allpass",
     .source_argc = 4,
     .kernel_symbol = "ylc_audio_dl_allpass_kernel",
     .emit = audio_builtin_emit_delay_line,
     .state_size = 0,
     .state_align = 8,
     .state_name = "dl_allpass.state",
     .lane_expand_mask =
         AUDIO_ARG_MASK(0) | AUDIO_ARG_MASK(2) | AUDIO_ARG_MASK(3),
     .arg_order = NULL,
     .kernel_argc = 0},

    {.name = "allpass",
     .source_argc = 4,
     .kernel_symbol = "ylc_audio_dl_allpass_kernel",
     .emit = audio_builtin_emit_delay_line,
     .state_size = 0,
     .state_align = 8,
     .state_name = "dl_allpass.state",
     .lane_expand_mask =
         AUDIO_ARG_MASK(0) | AUDIO_ARG_MASK(2) | AUDIO_ARG_MASK(3),
     .arg_order = NULL,
     .kernel_argc = 0},

    {.name = "pitchshift",
     .source_argc = 5,
     .kernel_symbol = "ylc_audio_pitchshift_kernel",
     .emit = audio_builtin_emit_pitchshift,
     .state_size = 0,
     .state_align = 8,
     .state_name = "pitchshift.state",
     .lane_expand_mask = 0,
     .arg_order = NULL,
     .kernel_argc = 0},

    {.name = "moogff",
     .source_argc = 4,
     .kernel_symbol = "ylc_audio_moogff_kernel",
     .emit = audio_builtin_emit_num_state,
     .state_size = sizeof(MoogFFState),
     .state_align = __alignof__(MoogFFState),
     .state_name = "moogff.state",
     .lane_expand_mask = AUDIO_ARG_MASK(0) | AUDIO_ARG_MASK(1) |
                         AUDIO_ARG_MASK(2) | AUDIO_ARG_MASK(3),
     .arg_order = NULL,
     .kernel_argc = 0},

    {.name = "limiter",
     .source_argc = 3,
     .kernel_symbol = NULL,
     .emit = audio_builtin_emit_limiter,
     .state_size = 0,
     .state_align = 8,
     .state_name = NULL,
     .lane_expand_mask = AUDIO_ARG_MASK(0) | AUDIO_ARG_MASK(2),
     .arg_order = NULL,
     .kernel_argc = 0},

    {.name = "hasher",
     .source_argc = 1,
     .kernel_symbol = "ylc_audio_hasher_kernel",
     .emit = audio_builtin_emit_num_stateless,
     .state_size = 0,
     .state_align = 0,
     .state_name = NULL,
     .lane_expand_mask = AUDIO_ARG_MASK(0),
     .arg_order = NULL,
     .kernel_argc = 0},

    {.name = "mixadd",
     .source_argc = 2,
     .kernel_symbol = NULL,
     .emit = audio_builtin_emit_mixadd,
     .state_size = 0,
     .state_align = 0,
     .state_name = NULL,
     .lane_expand_mask = AUDIO_ARG_MASK(1),
     .arg_order = NULL,
     .kernel_argc = 0},

    {.name = "resonator_bank",
     .source_argc = 3,
     .kernel_symbol = "ylc_audio_resonator_bank_kernel",
     .emit = emit_resonator_bank,
     .state_name = "resonator_bank.state"},

    {.name = "feedback_net",
     .source_argc = 5,
     .kernel_symbol = NULL,
     .emit = audio_builtin_emit_feedback_net,
     .state_size = 0,
     .state_align = 0,
     .state_name = NULL,
     .lane_expand_mask = AUDIO_ARG_MASK(4),
     .arg_order = NULL,
     .kernel_argc = 0},

    {.name = "delay_proc",
     .source_argc = 3,
     .kernel_symbol = NULL,
     .emit = audio_builtin_emit_delay_proc,
     .state_size = 0,
     .state_align = 0,
     .state_name = NULL,
     .lane_expand_mask = AUDIO_ARG_MASK(2),
     .arg_order = NULL,
     .kernel_argc = 0},

    /* disperser: a cascade of identical 2nd-order allpass sections all tuned
       to a single cutoff, modeled on the Kilohearts Disperser.
         disperser freq amount pinch x
       freq   - cutoff frequency (Hz)
       amount - [0,1] allpass order / number of active stages (0 = bypass)
       pinch  - [0,1] Q; inverted so 1 = chirpy (low Q, broad delay), 0 =
               concentrated group delay around the cutoff
       x      - input signal. All args may be per-channel (multi-lane). */
    {.name = "disperser",
     .source_argc = 4,
     .kernel_symbol = "ylc_audio_disperser_kernel",
     .emit = audio_builtin_emit_num_state,
     .state_size = sizeof(DisperserState),
     .state_align = __alignof__(DisperserState),
     .state_name = "disperser.state",
     .lane_expand_mask = AUDIO_ARG_MASK(0) | AUDIO_ARG_MASK(1) |
                         AUDIO_ARG_MASK(2) | AUDIO_ARG_MASK(3),
     .arg_order = NULL,
     .kernel_argc = 0},

    /* glue compressor: SSL-bus-style "glue" compressor with RMS detection,
       a soft knee and program-dependent dual attack/release ballistics
       (fast path catches transients, slow path holds the bus down).
         glue thresh ratio attack release knee makeup input
       thresh  - threshold in dB
       ratio   - compression ratio (1 = bypass)
       attack  - attack time in seconds
       release - release time in seconds
       knee    - soft-knee width in dB
       makeup  - output gain in dB
       input   - signal. All args may be per-channel (multi-lane). */
    {.name = "glue",
     .source_argc = 7,
     .kernel_symbol = "ylc_audio_glue_kernel",
     .emit = audio_builtin_emit_num_state,
     .state_size = sizeof(GlueCompState),
     .state_align = __alignof__(GlueCompState),
     .state_name = "glue.state",
     .lane_expand_mask = AUDIO_ARG_MASK(0) | AUDIO_ARG_MASK(1) |
                         AUDIO_ARG_MASK(2) | AUDIO_ARG_MASK(3) |
                         AUDIO_ARG_MASK(4) | AUDIO_ARG_MASK(5) |
                         AUDIO_ARG_MASK(6),
     .arg_order = NULL,
     .kernel_argc = 0},

    /* OTT: three fixed Linkwitz-Riley bands with Vital-style upward and
       downward compression. Args: depth upward downward attack release input.
     */
    {.name = "ott",
     .source_argc = 6,
     .kernel_symbol = "ylc_audio_ott_kernel",
     .emit = audio_builtin_emit_num_state,
     .state_size = sizeof(OttState),
     .state_align = __alignof__(OttState),
     .state_name = "ott.state",
     .lane_expand_mask = AUDIO_ARG_MASK(0) | AUDIO_ARG_MASK(1) |
                         AUDIO_ARG_MASK(2) | AUDIO_ARG_MASK(3) |
                         AUDIO_ARG_MASK(4) | AUDIO_ARG_MASK(5),
     .arg_order = NULL,
     .kernel_argc = 0},

    /* OTT with caller-selected low/high crossover frequencies. Args: depth
       upward downward attack release low_freq high_freq input. */
    {.name = "ott_freq",
     .source_argc = 8,
     .kernel_symbol = "ylc_audio_ott_freq_kernel",
     .emit = audio_builtin_emit_num_state,
     .state_size = sizeof(OttState),
     .state_align = __alignof__(OttState),
     .state_name = "ott_freq.state",
     .lane_expand_mask = AUDIO_ARG_MASK(0) | AUDIO_ARG_MASK(1) |
                         AUDIO_ARG_MASK(2) | AUDIO_ARG_MASK(3) |
                         AUDIO_ARG_MASK(4) | AUDIO_ARG_MASK(5) |
                         AUDIO_ARG_MASK(6) | AUDIO_ARG_MASK(7),
     .arg_order = NULL,
     .kernel_argc = 0},

    /* Plain three-band downward compressor using fixed Linkwitz-Riley
       crossovers. Args: threshold ratio attack release input. */
    {.name = "lr_comp",
     .source_argc = 5,
     .kernel_symbol = "ylc_audio_lr_comp_kernel",
     .emit = audio_builtin_emit_num_state,
     .state_size = sizeof(OttState),
     .state_align = __alignof__(OttState),
     .state_name = "lr_comp.state",
     .lane_expand_mask = AUDIO_ARG_MASK(0) | AUDIO_ARG_MASK(1) |
                         AUDIO_ARG_MASK(2) | AUDIO_ARG_MASK(3) |
                         AUDIO_ARG_MASK(4),
     .arg_order = NULL,
     .kernel_argc = 0},

    {.name = "arr_choose",
     .source_argc = 2,
     .kernel_symbol = "ylc_audio_arr_choose_kernel",
     .emit = audio_builtin_emit_array_trigger,
     .state_size = sizeof(ArrayChooseState),
     .state_align = __alignof__(ArrayChooseState),
     .state_name = "arr_choose.state",
     .lane_expand_mask = AUDIO_ARG_MASK(1),
     .arg_order = NULL,
     .kernel_argc = 0},

    {.name = "arr_seq",
     .source_argc = 2,
     .kernel_symbol = "ylc_audio_arr_seq_kernel",
     .emit = audio_builtin_emit_array_trigger,
     .state_size = sizeof(ArraySeqState),
     .state_align = __alignof__(ArraySeqState),
     .state_name = "arr_seq.state",
     .lane_expand_mask = AUDIO_ARG_MASK(1),
     .arg_order = NULL,
     .kernel_argc = 0},

    {.name = "cheby",
     .source_argc = 2,
     .kernel_symbol = "ylc_audio_cheby_kernel",
     .emit = audio_builtin_emit_tabread,
     .lane_expand_mask = AUDIO_ARG_MASK(1)},

    {.name = "shaper_sweep",
     .source_argc = 4,
     .kernel_symbol = "ylc_audio_shaper_sweep",
     .emit = emit_array_controls,
     .lane_expand_mask = AUDIO_ARG_MASK(2) | AUDIO_ARG_MASK(3)},

    {.name = "wavetable_osc",
     .source_argc = 4,
     .kernel_symbol = "ylc_audio_wavetable_osc",
     .emit = emit_array_controls,
     .state_size = sizeof(PhasorState),
     .state_align = __alignof__(PhasorState),
     .state_name = "wavetable.phase",
     .lane_expand_mask = AUDIO_ARG_MASK(2) | AUDIO_ARG_MASK(3)},

    {.name = "shaper",
     .source_argc = 2,
     .kernel_symbol = "ylc_audio_shaper_kernel",
     .emit = audio_builtin_emit_tabread,
     .lane_expand_mask = AUDIO_ARG_MASK(1)},

    {.name = "tabread",
     .source_argc = 2,
     .kernel_symbol = "ylc_audio_tabread_kernel",
     .emit = audio_builtin_emit_tabread,
     .state_size = 0,
     .state_align = 0,
     .state_name = NULL,
     .lane_expand_mask = AUDIO_ARG_MASK(1),
     .arg_order = NULL,
     .kernel_argc = 0},

    {.name = "tabread_samp",
     .source_argc = 2,
     .kernel_symbol = "ylc_audio_tabread_samp_kernel",
     .emit = audio_builtin_emit_tabread_samp,
     .state_size = 0,
     .state_align = 0,
     .state_name = NULL,
     .lane_expand_mask = AUDIO_ARG_MASK(1),
     .arg_order = NULL,
     .kernel_argc = 0},

    {.name = "sf_play",
     .source_argc = 4,
     .kernel_symbol = "sf_play_kernel",
     .emit = emit_sf_play,
     .state_size = sizeof(BufplayState),
     .state_align = __alignof__(BufplayState),
     .state_name = "sf.play",
     .lane_expand_mask =
         AUDIO_ARG_MASK(1) | AUDIO_ARG_MASK(2) | AUDIO_ARG_MASK(3)},

    {.name = SF_PLAY2,
     .source_argc = 4,
     .kernel_symbol = "sf_play_kernel",
     .emit = emit_sf_play,
     .state_size = sizeof(BufplayState),
     .state_align = __alignof__(BufplayState),
     .state_name = "sf.play2",
     .lane_expand_mask =
         AUDIO_ARG_MASK(1) | AUDIO_ARG_MASK(2) | AUDIO_ARG_MASK(3)},

    {.name = SF_PLAY_LOOP,
     .source_argc = 6,
     .kernel_symbol = "sf_play_loop_kernel",
     .emit = emit_sf_play,
     .state_size = sizeof(BufplayState),
     .state_align = __alignof__(BufplayState),
     .state_name = "sf.play_loop",
     .lane_expand_mask = AUDIO_ARG_MASK(1) | AUDIO_ARG_MASK(2) |
                         AUDIO_ARG_MASK(3) | AUDIO_ARG_MASK(4) |
                         AUDIO_ARG_MASK(5)},

    {.name = SF_PLAY_LOOP2,
     .source_argc = 6,
     .kernel_symbol = "sf_play_loop_kernel",
     .emit = emit_sf_play,
     .state_size = sizeof(BufplayState),
     .state_align = __alignof__(BufplayState),
     .state_name = "sf.play_loop2",
     .lane_expand_mask = AUDIO_ARG_MASK(1) | AUDIO_ARG_MASK(2) |
                         AUDIO_ARG_MASK(3) | AUDIO_ARG_MASK(4) |
                         AUDIO_ARG_MASK(5)},

    {.name = "sf_play_loop_xfade",
     .source_argc = 7,
     .kernel_symbol = "sf_play_loop_xfade_kernel",
     .emit = emit_sf_play,
     .state_size = sizeof(BufplayState),
     .state_align = __alignof__(BufplayState),
     .state_name = "sf.play_loop_xfade",
     .lane_expand_mask = AUDIO_ARG_MASK_ALL(7) & ~AUDIO_ARG_MASK(0)},

    {.name = SF_PLAY_LOOP_XFADE2,
     .source_argc = 7,
     .kernel_symbol = "sf_play_loop_xfade_kernel",
     .emit = emit_sf_play,
     .state_size = sizeof(BufplayState),
     .state_align = __alignof__(BufplayState),
     .state_name = "sf.play_loop_xfade2",
     .lane_expand_mask = AUDIO_ARG_MASK_ALL(7) & ~AUDIO_ARG_MASK(0)},

    {.name = "bufplay",
     .source_argc = 4,
     .kernel_symbol = "ylc_audio_bufplay_kernel",
     .emit = audio_builtin_emit_bufplay,
     .state_size = sizeof(BufplayState),
     .state_align = __alignof__(BufplayState),
     .state_name = "bufplay.state",
     .lane_expand_mask =
         AUDIO_ARG_MASK(1) | AUDIO_ARG_MASK(2) | AUDIO_ARG_MASK(3),
     .arg_order = NULL,
     .kernel_argc = 0},

    {.name = "mbufplay",
     .source_argc = 5,
     .kernel_symbol = "ylc_audio_mbufplay_kernel",
     .emit = audio_builtin_emit_mbufplay,
     .state_size = sizeof(BufplayState),
     .state_align = __alignof__(BufplayState),
     .state_name = "mbufplay.state",
     .lane_expand_mask =
         AUDIO_ARG_MASK(2) | AUDIO_ARG_MASK(3) | AUDIO_ARG_MASK(4),
     .arg_order = NULL,
     .kernel_argc = 0},

    {.name = "grains",
     .source_argc = 6,
     .kernel_symbol = "ylc_audio_grains_kernel",
     .emit = audio_builtin_emit_grains,
     .state_size = 0,
     .state_align = 8,
     .state_name = "grains.state",
     .lane_expand_mask = AUDIO_ARG_MASK(2) | AUDIO_ARG_MASK(3) |
                         AUDIO_ARG_MASK(4) | AUDIO_ARG_MASK(5),
     .arg_order = NULL,
     .kernel_argc = 0},

    {.name = "grains_env",
     .source_argc = 7,
     .kernel_symbol = "ylc_audio_grains_env_kernel",
     .emit = audio_builtin_emit_grains_env,
     .state_size = 0,
     .state_align = 8,
     .state_name = "grains_env.state",
     .lane_expand_mask = AUDIO_ARG_MASK(3) | AUDIO_ARG_MASK(4) |
                         AUDIO_ARG_MASK(5) | AUDIO_ARG_MASK(6),
     .arg_order = NULL,
     .kernel_argc = 0},

    {.name = "pm_osc",
     .source_argc = 3,
     .kernel_symbol = "ylc_audio_pm_osc_kernel",
     .emit = audio_builtin_emit_num_state,
     .state_size = sizeof(PmOscState),
     .state_align = __alignof__(PmOscState),
     .state_name = "pm_osc.state",
     .lane_expand_mask =
         AUDIO_ARG_MASK(0) | AUDIO_ARG_MASK(1) | AUDIO_ARG_MASK(2),
     .arg_order = audio_builtin_pm_osc_arg_order,
     .kernel_argc = 3},

    {.name = "scale",
     .source_argc = 3,
     .kernel_symbol = "ylc_audio_scale_kernel",
     .emit = audio_builtin_emit_num_stateless,
     .state_size = 0,
     .state_align = 0,
     .state_name = NULL,
     .lane_expand_mask =
         AUDIO_ARG_MASK(0) | AUDIO_ARG_MASK(1) | AUDIO_ARG_MASK(2),
     .arg_order = NULL,
     .kernel_argc = 0},

    {.name = "scale_bp",
     .source_argc = 3,
     .kernel_symbol = "ylc_audio_scale_bp_kernel",
     .emit = audio_builtin_emit_num_stateless,
     .state_size = 0,
     .state_align = 0,
     .state_name = NULL,
     .lane_expand_mask =
         AUDIO_ARG_MASK(0) | AUDIO_ARG_MASK(1) | AUDIO_ARG_MASK(2),
     .arg_order = NULL,
     .kernel_argc = 0},

    {.name = "lfnoise",
     .source_argc = 3,
     .kernel_symbol = "ylc_audio_lfnoise_kernel",
     .emit = audio_builtin_emit_num_state,
     .state_size = sizeof(LfNoiseState),
     .state_align = __alignof__(LfNoiseState),
     .state_name = "lfnoise.state",
     .lane_expand_mask =
         AUDIO_ARG_MASK(0) | AUDIO_ARG_MASK(1) | AUDIO_ARG_MASK(2),
     .arg_order = NULL,
     .kernel_argc = 0},

    {.name = "lfnoise0",
     .source_argc = 3,
     .kernel_symbol = "ylc_audio_lfnoise0_kernel",
     .emit = audio_builtin_emit_num_state,
     .state_size = sizeof(LfNoise0State),
     .state_align = __alignof__(LfNoise0State),
     .state_name = "lfnoise0.state",
     .lane_expand_mask =
         AUDIO_ARG_MASK(0) | AUDIO_ARG_MASK(1) | AUDIO_ARG_MASK(2),
     .arg_order = NULL,
     .kernel_argc = 0},

    {.name = "adsr",
     .source_argc = 5,
     .kernel_symbol = "ylc_audio_adsr_kernel",
     .emit = audio_builtin_emit_num_state,
     .state_size = sizeof(AdsrState),
     .state_align = __alignof__(AdsrState),
     .state_name = "adsr.state",
     .lane_expand_mask = AUDIO_ARG_MASK(0) | AUDIO_ARG_MASK(1) |
                         AUDIO_ARG_MASK(2) | AUDIO_ARG_MASK(3) |
                         AUDIO_ARG_MASK(4),
     .arg_order = NULL,
     .kernel_argc = 0},

    {.name = "adshr",
     .source_argc = 9,
     .kernel_symbol = "ylc_audio_adshr_kernel",
     .emit = audio_builtin_emit_num_state,
     .state_size = sizeof(AdshrState),
     .state_align = __alignof__(AdshrState),
     .state_name = "adshr.state",
     .lane_expand_mask =
         AUDIO_ARG_MASK(0) | AUDIO_ARG_MASK(1) | AUDIO_ARG_MASK(2) |
         AUDIO_ARG_MASK(3) | AUDIO_ARG_MASK(4) | AUDIO_ARG_MASK(5) |
         AUDIO_ARG_MASK(6) | AUDIO_ARG_MASK(7) | AUDIO_ARG_MASK(8),
     .arg_order = NULL,
     .kernel_argc = 0},

    {.name = "asr",
     .source_argc = 4,
     .kernel_symbol = "ylc_audio_asr_kernel",
     .emit = audio_builtin_emit_num_state,
     .state_size = sizeof(AsrState),
     .state_align = __alignof__(AsrState),
     .state_name = "asr.state",
     .lane_expand_mask = AUDIO_ARG_MASK(0) | AUDIO_ARG_MASK(1) |
                         AUDIO_ARG_MASK(2) | AUDIO_ARG_MASK(3),
     .arg_order = NULL,
     .kernel_argc = 0},

    {.name = "adsr_array",
     .source_argc = 2,
     .kernel_symbol = "ylc_audio_adsr_array_kernel",
     .emit = audio_builtin_emit_adsr_array,
     .state_size = sizeof(AdsrState),
     .state_align = __alignof__(AdsrState),
     .state_name = "adsr_array.state",
     .lane_expand_mask = AUDIO_ARG_MASK(1),
     .arg_order = NULL,
     .kernel_argc = 0},

    {.name = "array_env",
     .source_argc = 3,
     .kernel_symbol = "ylc_audio_array_env_kernel",
     .emit = emit_array_controls,
     .state_size = sizeof(ArrayEnvState),
     .state_align = __alignof__(ArrayEnvState),
     .state_name = "array_env.state",
     .lane_expand_mask = AUDIO_ARG_MASK(1) | AUDIO_ARG_MASK(2),
     .arg_order = NULL,
     .kernel_argc = 0},

    {.name = "list_env",
     .source_argc = 3,
     .kernel_symbol = "ylc_audio_list_env_kernel",
     .emit = audio_builtin_emit_list_env,
     .state_size = sizeof(ListEnvState),
     .state_align = __alignof__(ListEnvState),
     .state_name = "list_env.state",
     .lane_expand_mask = AUDIO_ARG_MASK(1) | AUDIO_ARG_MASK(2),
     .arg_order = NULL,
     .kernel_argc = 0},

    {.name = "array_of_buf",
     .source_argc = 1,
     .kernel_symbol = "ylc_audio_array_of_buf",
     .emit = audio_builtin_emit_array_of_buf,
     .state_size = 0,
     .state_align = 0,
     .state_name = NULL,
     .lane_expand_mask = 0,
     .arg_order = NULL,
     .kernel_argc = 0},

    {.name = "bufsize",
     .source_argc = 1,
     .kernel_symbol = "ylc_audio_bufsize",
     .emit = audio_builtin_emit_bufsize,
     .state_size = 0,
     .state_align = 0,
     .state_name = NULL,
     .lane_expand_mask = 0,
     .arg_order = NULL,
     .kernel_argc = 0},

    {.name = "sah",
     .source_argc = 2,
     .kernel_symbol = "ylc_audio_sah_kernel",
     .emit = audio_builtin_emit_num_state,
     .state_size = sizeof(SahState),
     .state_align = __alignof__(SahState),
     .state_name = "sah.state",
     .lane_expand_mask = AUDIO_ARG_MASK_ALL(2),
     .arg_order = NULL,
     .kernel_argc = 0},

    /* sum: reduce every input lane to one output lane. */
    {.name = "sum",
     .source_argc = 1,
     .kernel_symbol = NULL,
     .emit = audio_builtin_emit_sum,
     .state_size = 0,
     .state_align = 0,
     .state_name = NULL,
     .lane_expand_mask = 0,
     .arg_order = NULL,
     .kernel_argc = 0},

    /* mix: down/up-mix a multi-lane signal into N output channels.
       mix N signal  -- N is a compile-time Int (output channel count); signal
       has some lane count L. The input lanes are summed into N outputs by
       grouping (L/N lanes per output, remainder spread), so e.g. a 3-lane
       signal mixed to 2 channels. No C kernel / no state -- the mixing is
       pure MIR glue (sums of the input lanes). Output lane count = N. */
    {.name = "mix",
     .source_argc = 2,
     .kernel_symbol = NULL,
     .emit = audio_builtin_emit_mix,
     .state_size = 0,
     .state_align = 0,
     .state_name = NULL,
     .lane_expand_mask = 0,
     .arg_order = NULL,
     .kernel_argc = 0},

    /* splay: distribute all input lanes across N output lanes with
       equal-power panning and 1/sqrt(input_lanes) compensation. */
    {.name = "splay",
     .source_argc = 2,
     .kernel_symbol = NULL,
     .emit = audio_builtin_emit_splay,
     .state_size = 0,
     .state_align = 0,
     .state_name = NULL,
     .lane_expand_mask = 0,
     .arg_order = NULL,
     .kernel_argc = 0},

    /* pan: distribute a mono (1-lane) signal across N output channels using a
       pan position. pan N pos signal  -- N is a compile-time Int (output
       channel count, e.g. 2 for stereo); pos in [0,1] (0 = hard first channel,
       1 = hard last channel); signal is 1-lane. Equal-power panning computes a
       per-channel gain and scales the mono signal. No C kernel / no state --
       pure MIR glue. Output lane count = N. */
    {.name = "pan",
     .source_argc = 3,
     .kernel_symbol = NULL,
     .emit = audio_builtin_emit_pan,
     .state_size = 0,
     .state_align = 0,
     .state_name = NULL,
     .lane_expand_mask = 0,
     .arg_order = NULL,
     .kernel_argc = 0},
};

static const AudioBuiltin *audio_mir_find_builtin(const char *name) {
  if (!name) {
    return NULL;
  }
  size_t count = sizeof(audio_builtins) / sizeof(audio_builtins[0]);
  for (size_t i = 0; i < count; i++) {
    if (audio_builtins[i].name && strcmp(audio_builtins[i].name, name) == 0) {
      return &audio_builtins[i];
    }
  }
  return NULL;
}

static int audio_mir_fn_type_arity(Type *type) {
  if (!type || type->kind != T_FN) {
    return 0;
  }
  if (type->data.T_FN.from && type->data.T_FN.from->kind == T_VOID) {
    return 0;
  }

  int arity = 0;
  for (Type *cursor = type;
       cursor && cursor->kind == T_FN && !is_closure(cursor->data.T_FN.to);
       cursor = cursor->data.T_FN.to) {
    arity++;
  }
  return arity;
}

static int audio_mir_builtin_arity(AudioCompileCtx *audio, const char *name) {
  const AudioBuiltin *builtin = audio_mir_find_builtin(name);
  if (!builtin) {
    return 0;
  }

  MirProgram *program =
      audio->kernel_builder ? audio->kernel_builder->program : audio->program;
  MirSymbol *symbol = mir_ctx_lookup_symbol(program, audio->mir_ctx, name);
  if (symbol) {
    return audio_mir_fn_type_arity(symbol->type);
  }
  return builtin->source_argc > (size_t)INT_MAX ? 0 : (int)builtin->source_argc;
}

static AudioValue audio_mir_emit_trig_value(AudioCompileCtx *audio, Ast *origin,
                                            AudioValue freq) {
  AudioValue values[] = {freq};
  AudioMirKernelArgLanes args[1];
  int lanes = 0;
  if (!audio_mir_normalize_num_kernel_args(audio, origin, values, args, 1,
                                           &lanes)) {
    return AUDIO_VALUE_NULL;
  }

  MirBuilder *b = audio->kernel_builder;
  MirValueId *samples =
      lanes > 1 ? audio_mir_alloc_lane_values(audio, lanes) : NULL;
  if (lanes > 1 && !samples) {
    return AUDIO_VALUE_NULL;
  }

  Type *params[] = {audio->ptr_double_type, &t_num, &t_num};
  size_t params_len = sizeof(params) / sizeof(params[0]);
  Type *kernel_type =
      audio_mir_fn_type(audio->arena, params, params_len, &t_num);
  if (!kernel_type) {
    return AUDIO_VALUE_NULL;
  }

  for (int lane = 0; lane < lanes; lane++) {
    bool once = audio_mir_value_is_const_zero(audio, args[0].values[lane]);
    const char *kernel_symbol =
        once ? "ylc_audio_trig_once_kernel" : "ylc_audio_trig_kernel";
    const char *state_name = once ? "trig.once.state" : "trig.state";
    const char *slot_name =
        lanes > 1 ? mir_arena_printf(audio->arena, "%s.%d", state_name, lane)
                  : state_name;
    size_t state_size = once ? sizeof(TrigOnceState) : sizeof(TrigState);
    size_t state_align =
        once ? __alignof__(TrigOnceState) : __alignof__(TrigState);

    AudioStateSlot *slot = audio_mir_reserve_state_slot(
        audio, &t_num, state_size, state_align, slot_name);
    MirValueId state_ptr = audio_mir_state_slot_ptr(
        audio, b, origin, audio->state_param, slot->offset, &t_num);
    MirValueId kernel_fn =
        audio_mir_extern_ref(b, kernel_symbol, kernel_type, origin);
    MirValueId call_args[] = {state_ptr, audio->spf_param,
                              args[0].values[lane]};
    MirValueId sample = mir_call_value(b, &t_num, origin, kernel_fn,
                                       kernel_type, call_args, params_len);
    if (sample == MIR_NO_VALUE) {
      return AUDIO_VALUE_NULL;
    }
    if (lanes == 1) {
      return audio_mir_value(&t_num, sample, 1);
    }
    samples[lane] = sample;
  }

  return audio_mir_multi_value(audio, origin, origin->type, samples, lanes);
}

static AudioValue audio_mir_emit_trig_retrig_value(AudioCompileCtx *audio,
                                                   Ast *origin, AudioValue freq,
                                                   AudioValue retrig) {
  AudioValue values[] = {freq, retrig};
  AudioMirKernelArgLanes args[2];
  int lanes = 0;

  if (!audio_mir_normalize_num_kernel_args(audio, origin, values, args, 2,
                                           &lanes)) {
    return AUDIO_VALUE_NULL;
  }

  MirBuilder *b = audio->kernel_builder;
  MirValueId *samples =
      lanes > 1 ? audio_mir_alloc_lane_values(audio, lanes) : NULL;
  if (lanes > 1 && !samples) {
    return AUDIO_VALUE_NULL;
  }

  Type *params[] = {audio->ptr_double_type, &t_num, &t_num, &t_num};
  size_t params_len = sizeof(params) / sizeof(params[0]);
  printf("trig_retrig params len %d\n", params_len);
  Type *kernel_type =
      audio_mir_fn_type(audio->arena, params, params_len, &t_num);
  if (!kernel_type) {
    return AUDIO_VALUE_NULL;
  }

  for (int lane = 0; lane < lanes; lane++) {
    const char *kernel_symbol = "ylc_audio_trig_retrig_kernel";
    const char *state_name = "trig.state";
    const char *slot_name =
        lanes > 1 ? mir_arena_printf(audio->arena, "%s.%d", state_name, lane)
                  : state_name;
    size_t state_size = sizeof(TrigState);
    size_t state_align = __alignof__(TrigState);

    AudioStateSlot *slot = audio_mir_reserve_state_slot(
        audio, &t_num, state_size, state_align, slot_name);
    MirValueId state_ptr = audio_mir_state_slot_ptr(
        audio, b, origin, audio->state_param, slot->offset, &t_num);
    MirValueId kernel_fn =
        audio_mir_extern_ref(b, kernel_symbol, kernel_type, origin);

    MirValueId call_args[] = {state_ptr, audio->spf_param, args[0].values[lane],
                              args[1].values[lane]};
    MirValueId sample = mir_call_value(b, &t_num, origin, kernel_fn,
                                       kernel_type, call_args, params_len);
    if (sample == MIR_NO_VALUE) {
      return AUDIO_VALUE_NULL;
    }
    if (lanes == 1) {
      return audio_mir_value(&t_num, sample, 1);
    }
    samples[lane] = sample;
  }

  return audio_mir_multi_value(audio, origin, origin->type, samples, lanes);
}

static bool audio_mir_delay_state_size(AudioCompileCtx *audio,
                                       AudioValue max_delay_value,
                                       const char *name, size_t *out_state_size,
                                       int32_t *out_max_samples) {
  if (!audio || !out_state_size || !out_max_samples ||
      audio_mir_value_lane_count(max_delay_value) != 1) {
    fprintf(stderr, "Error: %s expects a constant scalar max delay\n",
            name ? name : "delay");
    return false;
  }

  double max_delay_secs = 0.0;
  if (!audio_mir_value_const_double(audio, max_delay_value.value,
                                    &max_delay_secs) ||
      !isfinite(max_delay_secs) || max_delay_secs <= 0.0) {
    fprintf(stderr, "Error: %s max delay must be a constant > 0\n",
            name ? name : "delay");
    return false;
  }

  int sample_rate = ctx_sample_rate();
  if (sample_rate <= 0) {
    sample_rate = 48000;
  }
  double samples_f = ceil(max_delay_secs * (double)sample_rate) + 2.0;
  if (!isfinite(samples_f) || samples_f > (double)INT_MAX) {
    fprintf(stderr, "Error: %s max delay is too large\n",
            name ? name : "delay");
    return false;
  }

  int32_t max_samples = (int32_t)samples_f;
  if (max_samples < 2) {
    max_samples = 2;
  }

  size_t sample_count = (size_t)max_samples;
  if (sample_count > (SIZE_MAX - sizeof(DelayLineState)) / sizeof(double)) {
    fprintf(stderr, "Error: %s delay state is too large\n",
            name ? name : "delay");
    return false;
  }

  size_t state_size = sizeof(DelayLineState) + (sample_count * sizeof(double));
  if (state_size > (size_t)INT_MAX) {
    fprintf(stderr, "Error: %s delay state is too large\n",
            name ? name : "delay");
    return false;
  }
  *out_state_size = audio_mir_align_up(state_size, 8);
  *out_max_samples = max_samples;
  return true;
}

typedef struct AudioMirArrayParts {
  MirValueId size;
  MirValueId offset;
  MirValueId data;
} AudioMirArrayParts;

static bool audio_mir_extract_array_parts(AudioCompileCtx *audio, Ast *origin,
                                          AudioValue array_value,
                                          AudioMirArrayParts *out);

static AudioValue audio_mir_emit_delay_line_values(
    AudioCompileCtx *audio, Ast *origin, AudioValue delay_secs,
    AudioValue max_delay_secs, AudioValue feedback, AudioValue input,
    const char *kernel_symbol, const char *state_name,
    uint64_t control_expand_mask) {
  if (!kernel_symbol || !state_name) {
    return AUDIO_VALUE_NULL;
  }

  size_t state_size = 0;
  int32_t max_samples = 0;
  if (!audio_mir_delay_state_size(audio, max_delay_secs, state_name,
                                  &state_size, &max_samples)) {
    return AUDIO_VALUE_NULL;
  }

  AudioValue controls[] = {delay_secs, feedback, input};
  AudioMirKernelArgLanes control_args[3];
  int lanes = 0;
  if (!audio_mir_normalize_num_kernel_args_masked(
          audio, origin, controls, control_args, 3, control_expand_mask, 0,
          &lanes)) {
    return AUDIO_VALUE_NULL;
  }
  if (lanes <= 0) {
    return AUDIO_VALUE_NULL;
  }

  MirBuilder *b = audio->kernel_builder;
  Type *params[] = {
      audio->ptr_char_type, &t_num, &t_int, &t_num, &t_num, &t_num};
  Type *kernel_type = audio_mir_fn_type(
      audio->arena, params, sizeof(params) / sizeof(params[0]), &t_num);
  MirValueId kernel_fn =
      audio_mir_extern_ref(b, kernel_symbol, kernel_type, origin);
  if (!kernel_type || kernel_fn == MIR_NO_VALUE) {
    return AUDIO_VALUE_NULL;
  }

  MirValueId *samples =
      lanes > 1 ? audio_mir_alloc_lane_values(audio, lanes) : NULL;
  if (lanes > 1 && !samples) {
    return AUDIO_VALUE_NULL;
  }

  for (int lane = 0; lane < lanes; lane++) {
    const char *slot_name =
        lanes > 1 ? mir_arena_printf(audio->arena, "%s.%d", state_name, lane)
                  : state_name;
    AudioStateSlot *slot =
        audio_mir_reserve_state_block(audio, state_size, 8, slot_name);
    if (!slot) {
      return AUDIO_VALUE_NULL;
    }

    MirValueId state_ptr = audio_mir_state_slot_ptr(
        audio, b, origin, audio->state_param, slot->offset, &t_char);
    if (state_ptr == MIR_NO_VALUE) {
      return AUDIO_VALUE_NULL;
    }

    MirValueId call_args[] = {
        state_ptr,
        audio->spf_param,
        mir_const_int(b, &t_int, origin, max_samples),
        control_args[0].values[lane],
        control_args[1].values[lane],
        control_args[2].values[lane],
    };
    MirValueId sample =
        mir_call_value(b, &t_num, origin, kernel_fn, kernel_type, call_args,
                       sizeof(call_args) / sizeof(call_args[0]));
    if (sample == MIR_NO_VALUE) {
      return AUDIO_VALUE_NULL;
    }
    if (lanes == 1) {
      return audio_mir_value(&t_num, sample, 1);
    }
    samples[lane] = sample;
  }

  return audio_mir_multi_value(audio, origin, origin->type, samples, lanes);
}

static AudioValue audio_mir_emit_kill_on_end_value(AudioCompileCtx *audio,
                                                   Ast *origin,
                                                   AudioValue signal) {
  AudioValue values[] = {signal};
  AudioMirKernelArgLanes signal_arg[1];
  int lanes = 0;
  if (!audio_mir_normalize_num_kernel_args(audio, origin, values, signal_arg, 1,
                                           &lanes)) {
    return AUDIO_VALUE_NULL;
  }

  MirValueId *node_values = audio_mir_alloc_lane_values(audio, lanes);
  if (!node_values) {
    return AUDIO_VALUE_NULL;
  }
  for (int lane = 0; lane < lanes; lane++) {
    node_values[lane] = audio->node_param;
  }

  AudioMirKernelArgLanes args[] = {
      {.type = &t_ptr, .values = node_values},
      signal_arg[0],
  };
  return audio_mir_emit_kernel_call_lanes(
      audio, origin, "ylc_audio_kill_on_end_kernel", "kill_on_end.state",
      sizeof(KillOnEndState), __alignof__(KillOnEndState), lanes, args, 2);
}

static AudioValue audio_mir_emit_tabread_values(AudioCompileCtx *audio,
                                                Ast *origin, AudioValue table,
                                                AudioValue phase,
                                                const char *kernel_symbol) {
  AudioValue phase_values[] = {phase};
  AudioMirKernelArgLanes phase_arg[1];
  int lanes = 0;
  if (!audio_mir_normalize_num_kernel_args(audio, origin, phase_values,
                                           phase_arg, 1, &lanes)) {
    return AUDIO_VALUE_NULL;
  }

  AudioMirArrayParts parts;
  if (!audio_mir_extract_array_parts(audio, origin, table, &parts)) {
    return AUDIO_VALUE_NULL;
  }

  MirBuilder *b = audio->kernel_builder;

  Type *params[] = {audio->ptr_double_type, &t_num, &t_int, &t_int,
                    audio->ptr_double_type, &t_num};
  Type *kernel_type = audio_mir_fn_type(
      audio->arena, params, sizeof(params) / sizeof(params[0]), &t_num);
  MirValueId kernel_fn =
      audio_mir_extern_ref(b, kernel_symbol, kernel_type, origin);
  MirValueId state_arg = audio_mir_state_base_arg(audio, origin);

  MirValueId *samples =
      lanes > 1 ? audio_mir_alloc_lane_values(audio, lanes) : NULL;
  if (lanes > 1 && !samples) {
    return AUDIO_VALUE_NULL;
  }

  for (int lane = 0; lane < lanes; lane++) {
    MirValueId args[] = {state_arg,  audio->spf_param,
                         parts.size, parts.offset,
                         parts.data, phase_arg[0].values[lane]};
    MirValueId sample =
        mir_call_value(b, &t_num, origin, kernel_fn, kernel_type, args,
                       sizeof(args) / sizeof(args[0]));
    if (sample == MIR_NO_VALUE) {
      return AUDIO_VALUE_NULL;
    }
    if (lanes == 1) {
      return audio_mir_value(&t_num, sample, 1);
    }
    samples[lane] = sample;
  }

  return audio_mir_multi_value(audio, origin, origin->type, samples, lanes);
}

static AudioValue audio_mir_emit_bufplay_values(
    AudioCompileCtx *audio, Ast *origin, AudioValue buffer, AudioValue rate,
    AudioValue start_pos, AudioValue trig, const char *kernel_symbol,
    uint64_t control_expand_mask) {
  if (!kernel_symbol || buffer.value == MIR_NO_VALUE) {
    return AUDIO_VALUE_NULL;
  }

  AudioValue controls[] = {rate, start_pos, trig};
  AudioMirKernelArgLanes control_args[3];
  int control_lanes = 0;
  if (!audio_mir_normalize_num_kernel_args_masked(
          audio, origin, controls, control_args, 3, control_expand_mask, 0,
          &control_lanes)) {
    return AUDIO_VALUE_NULL;
  }

  int lanes = control_lanes;
  if (lanes <= 0) {
    return AUDIO_VALUE_NULL;
  }

  MirBuilder *b = audio->kernel_builder;
  Type *params[] = {audio->ptr_double_type, &t_num, &t_int, &t_int,
                    audio->ptr_double_type, &t_num, &t_num, &t_num};
  Type *kernel_type = audio_mir_fn_type(
      audio->arena, params, sizeof(params) / sizeof(params[0]), &t_num);
  if (!kernel_type) {
    return AUDIO_VALUE_NULL;
  }

  MirValueId kernel_fn =
      audio_mir_extern_ref(b, kernel_symbol, kernel_type, origin);
  if (kernel_fn == MIR_NO_VALUE) {
    return AUDIO_VALUE_NULL;
  }

  MirValueId *samples =
      lanes > 1 ? audio_mir_alloc_lane_values(audio, lanes) : NULL;
  if (lanes > 1 && !samples) {
    return AUDIO_VALUE_NULL;
  }

  for (int lane = 0; lane < lanes; lane++) {
    AudioMirArrayParts parts;
    if (!audio_mir_extract_array_parts(audio, origin, buffer, &parts)) {
      return AUDIO_VALUE_NULL;
    }

    const char *slot_name =
        lanes > 1 ? mir_arena_printf(audio->arena, "bufplay.state.%d", lane)
                  : "bufplay.state";
    AudioStateSlot *slot =
        audio_mir_reserve_state_slot(audio, &t_num, sizeof(BufplayState),
                                     __alignof__(BufplayState), slot_name);
    if (!slot) {
      return AUDIO_VALUE_NULL;
    }
    MirValueId state_ptr = audio_mir_state_slot_ptr(
        audio, b, origin, audio->state_param, slot->offset, &t_num);
    if (state_ptr == MIR_NO_VALUE) {
      return AUDIO_VALUE_NULL;
    }

    MirValueId call_args[] = {state_ptr,
                              audio->spf_param,
                              parts.size,
                              parts.offset,
                              parts.data,
                              control_args[0].values[lane],
                              control_args[1].values[lane],
                              control_args[2].values[lane]};
    MirValueId sample =
        mir_call_value(b, &t_num, origin, kernel_fn, kernel_type, call_args,
                       sizeof(call_args) / sizeof(call_args[0]));
    if (sample == MIR_NO_VALUE) {
      return AUDIO_VALUE_NULL;
    }
    if (lanes == 1) {
      return audio_mir_value(&t_num, sample, 1);
    }
    samples[lane] = sample;
  }

  return audio_mir_multi_value(audio, origin, origin->type, samples, lanes);
}

static AudioValue audio_mir_emit_mbufplay_values(
    AudioCompileCtx *audio, Ast *origin, AudioValue channel_count,
    AudioValue buffer, AudioValue rate, AudioValue start_pos, AudioValue trig,
    const char *kernel_symbol, uint64_t control_expand_mask) {
  if (!kernel_symbol) {
    return AUDIO_VALUE_NULL;
  }

  if (audio_mir_value_lane_count(channel_count) != 1) {
    fprintf(stderr,
            "Error: mbufplay expects a constant scalar channel count\n");
    return AUDIO_VALUE_NULL;
  }

  int channels = 0;
  if (!audio_mir_value_const_int(audio, channel_count.value, &channels)) {
    fprintf(stderr,
            "Error: mbufplay expects a constant integer channel count\n");
    return AUDIO_VALUE_NULL;
  }
  if (channels <= 0) {
    fprintf(stderr, "Error: mbufplay channel count must be > 0\n");
    return AUDIO_VALUE_NULL;
  }

  if (buffer.value == MIR_NO_VALUE || audio_mir_value_lane_count(buffer) <= 0) {
    return AUDIO_VALUE_NULL;
  }

  AudioValue controls[] = {rate, start_pos, trig};
  AudioMirKernelArgLanes control_args[3];
  int control_lanes = 0;
  if (!audio_mir_normalize_num_kernel_args_masked(
          audio, origin, controls, control_args, 3, control_expand_mask,
          channels, &control_lanes)) {
    return AUDIO_VALUE_NULL;
  }

  MirBuilder *b = audio->kernel_builder;
  Type *params[] = {
      audio->ptr_double_type, &t_num, &t_int, &t_int, &t_int, &t_int,
      audio->ptr_double_type, &t_num, &t_num, &t_num};
  Type *kernel_type = audio_mir_fn_type(
      audio->arena, params, sizeof(params) / sizeof(params[0]), &t_num);
  if (!kernel_type) {
    return AUDIO_VALUE_NULL;
  }

  MirValueId kernel_fn =
      audio_mir_extern_ref(b, kernel_symbol, kernel_type, origin);
  if (kernel_fn == MIR_NO_VALUE) {
    return AUDIO_VALUE_NULL;
  }

  AudioMirArrayParts parts;
  if (!audio_mir_extract_array_parts(audio, origin, buffer, &parts)) {
    return AUDIO_VALUE_NULL;
  }

  MirValueId *samples = audio_mir_alloc_lane_values(audio, channels);
  if (!samples) {
    return AUDIO_VALUE_NULL;
  }

  for (int lane = 0; lane < channels; lane++) {
    const char *slot_name =
        channels > 1 ? mir_arena_printf(audio->arena, "mbufplay.state.%d", lane)
                     : "mbufplay.state";
    AudioStateSlot *slot =
        audio_mir_reserve_state_slot(audio, &t_num, sizeof(BufplayState),
                                     __alignof__(BufplayState), slot_name);
    if (!slot) {
      return AUDIO_VALUE_NULL;
    }
    MirValueId state_ptr = audio_mir_state_slot_ptr(
        audio, b, origin, audio->state_param, slot->offset, &t_num);
    if (state_ptr == MIR_NO_VALUE) {
      return AUDIO_VALUE_NULL;
    }

    MirValueId call_args[] = {
        state_ptr,
        audio->spf_param,
        mir_const_int(b, &t_int, origin, channels),
        mir_const_int(b, &t_int, origin, lane),
        parts.size,
        parts.offset,
        parts.data,
        control_args[0].values[lane],
        control_args[1].values[lane],
        control_args[2].values[lane],
    };
    MirValueId sample =
        mir_call_value(b, &t_num, origin, kernel_fn, kernel_type, call_args,
                       sizeof(call_args) / sizeof(call_args[0]));
    if (sample == MIR_NO_VALUE) {
      return AUDIO_VALUE_NULL;
    }
    if (channels == 1) {
      return audio_mir_value(&t_num, sample, 1);
    }
    samples[lane] = sample;
  }

  return audio_mir_multi_value(audio, origin, origin->type, samples, channels);
}

static bool audio_mir_extract_array_parts(AudioCompileCtx *audio, Ast *origin,
                                          AudioValue array_value,
                                          AudioMirArrayParts *out) {
  if (!audio || !audio->kernel_builder || !out ||
      audio_mir_value_lane_count(array_value) <= 0) {
    return false;
  }

  MirBuilder *b = audio->kernel_builder;
  MirValueId value = audio_mir_value_lane(array_value, 0);
  if (value == MIR_NO_VALUE) {
    return false;
  }

  MirValueId size = mir_tuple_get(b, &t_int, origin, value, 0);
  MirValueId offset = mir_tuple_get(b, &t_int, origin, value, 1);
  MirValueId data = mir_tuple_get(b, audio->ptr_double_type, origin, value, 2);
  if (size == MIR_NO_VALUE || offset == MIR_NO_VALUE || data == MIR_NO_VALUE) {
    return false;
  }

  *out = (AudioMirArrayParts){
      .size = size,
      .offset = offset,
      .data = data,
  };
  return true;
}

static int fixed_array_len(AudioCompileCtx *audio, AudioValue array) {
  MirInstr *instr =
      mir_function_find_def_instr(audio->kernel_builder->fn, array.value);
  int size;
  if (instr && instr->kind == MIR_CONSTRUCT &&
      instr->data.construct.kind == MIR_CONSTRUCT_TUPLE &&
      instr->data.construct.items.len == 3 &&
      audio_mir_value_const_int(audio, instr->data.construct.items.items[0],
                                &size)) {
    return size;
  }
  return -1;
}

static AudioValue emit_resonator_bank(const AudioBuiltin *builtin,
                                     AudioCompileCtx *audio, Ast *origin,
                                     AudioValue *args, size_t argc) {
  (void)argc;
  AudioMirArrayParts freqs, rings;
  if (!audio_mir_extract_array_parts(audio, origin, args[0], &freqs) ||
      !audio_mir_extract_array_parts(audio, origin, args[1], &rings)) {
    return AUDIO_VALUE_NULL;
  }

  // The shorter known array bounds the state needed by the render kernel.
  int capacity = fixed_array_len(audio, args[0]);
  int ring_count = fixed_array_len(audio, args[1]);
  if (capacity < 0 || (ring_count >= 0 && ring_count < capacity)) {
    capacity = ring_count;
  }
  if (capacity < 0) {
    fprintf(stderr, "audio_jit: resonator_bank needs a fixed array length\n");
    return AUDIO_VALUE_NULL;
  }

  AudioMirKernelArgLanes input[1];
  int lanes;
  if (!audio_mir_normalize_num_kernel_args(audio, origin, args + 2, input, 1,
                                           &lanes)) {
    return AUDIO_VALUE_NULL;
  }

  size_t modes = capacity ? (size_t)capacity : 1;
  size_t state_start = audio_mir_align_up(audio->state_cursor,
                                          __alignof__(ResonatorState));
  if (state_start > INT_MAX ||
      modes > (INT_MAX - state_start) / (size_t)lanes / sizeof(ResonatorState)) {
    fprintf(stderr, "audio_jit: resonator_bank state is too large\n");
    return AUDIO_VALUE_NULL;
  }

  MirBuilder *b = audio->kernel_builder;
  Type *params[] = {audio->ptr_char_type, &t_num,
                     &t_int, &t_int, audio->ptr_double_type,
                     &t_int, &t_int, audio->ptr_double_type, &t_num};
  Type *type = audio_mir_fn_type(audio->arena, params,
                                 sizeof(params) / sizeof(params[0]), &t_num);
  MirValueId kernel =
      audio_mir_extern_ref(b, builtin->kernel_symbol, type, origin);
  MirValueId *samples = audio_mir_alloc_lane_values(audio, lanes);
  if (kernel == MIR_NO_VALUE || !samples) {
    return AUDIO_VALUE_NULL;
  }

  for (int lane = 0; lane < lanes; lane++) {
    AudioStateSlot *slot = audio_mir_reserve_state_block(
        audio, modes * sizeof(ResonatorState), __alignof__(ResonatorState),
        builtin->state_name);
    if (!slot) {
      return AUDIO_VALUE_NULL;
    }
    MirValueId state = audio_mir_state_slot_ptr(
        audio, b, origin, audio->state_param, slot->offset, &t_char);
    MirValueId call_args[] = {state, audio->spf_param,
                              freqs.size, freqs.offset, freqs.data,
                              rings.size, rings.offset, rings.data,
                              input[0].values[lane]};
    samples[lane] = mir_call_value(b, &t_num, origin, kernel, type, call_args,
                                   sizeof(call_args) / sizeof(call_args[0]));
    if (samples[lane] == MIR_NO_VALUE) {
      return AUDIO_VALUE_NULL;
    }
  }
  return audio_mir_multi_value(audio, origin, origin->type, samples, lanes);
}

static AudioValue audio_mir_emit_array_trigger_values(
    AudioCompileCtx *audio, Ast *origin, AudioValue array, AudioValue trig,
    const char *kernel_symbol, const char *state_name, size_t state_size,
    size_t state_align, uint64_t trig_expand_mask) {
  if (!kernel_symbol || !state_name) {
    return AUDIO_VALUE_NULL;
  }

  AudioMirArrayParts parts = {0};
  if (!audio_mir_extract_array_parts(audio, origin, array, &parts)) {
    return AUDIO_VALUE_NULL;
  }

  AudioValue trig_values[] = {trig};
  AudioMirKernelArgLanes trig_arg[1];
  int lanes = 0;
  if (!audio_mir_normalize_num_kernel_args_masked(audio, origin, trig_values,
                                                  trig_arg, 1, trig_expand_mask,
                                                  0, &lanes)) {
    return AUDIO_VALUE_NULL;
  }
  if (lanes <= 0) {
    return AUDIO_VALUE_NULL;
  }

  MirBuilder *b = audio->kernel_builder;
  Type *params[] = {audio->ptr_char_type,   &t_num, &t_int, &t_int,
                    audio->ptr_double_type, &t_num};
  Type *kernel_type = audio_mir_fn_type(
      audio->arena, params, sizeof(params) / sizeof(params[0]), &t_num);
  MirValueId kernel_fn =
      audio_mir_extern_ref(b, kernel_symbol, kernel_type, origin);
  if (!kernel_type || kernel_fn == MIR_NO_VALUE) {
    return AUDIO_VALUE_NULL;
  }

  MirValueId *samples =
      lanes > 1 ? audio_mir_alloc_lane_values(audio, lanes) : NULL;
  if (lanes > 1 && !samples) {
    return AUDIO_VALUE_NULL;
  }

  for (int lane = 0; lane < lanes; lane++) {
    const char *slot_name =
        lanes > 1 ? mir_arena_printf(audio->arena, "%s.%d", state_name, lane)
                  : state_name;
    AudioStateSlot *slot = audio_mir_reserve_state_block(
        audio, state_size, state_align, slot_name);
    if (!slot) {
      return AUDIO_VALUE_NULL;
    }
    MirValueId state_ptr = audio_mir_state_slot_ptr(
        audio, b, origin, audio->state_param, slot->offset, &t_char);
    if (state_ptr == MIR_NO_VALUE) {
      return AUDIO_VALUE_NULL;
    }

    MirValueId call_args[] = {state_ptr,  audio->spf_param,
                              parts.size, parts.offset,
                              parts.data, trig_arg[0].values[lane]};
    MirValueId sample =
        mir_call_value(b, &t_num, origin, kernel_fn, kernel_type, call_args,
                       sizeof(call_args) / sizeof(call_args[0]));
    if (sample == MIR_NO_VALUE) {
      return AUDIO_VALUE_NULL;
    }
    if (lanes == 1) {
      return audio_mir_value(&t_num, sample, 1);
    }
    samples[lane] = sample;
  }

  return audio_mir_multi_value(audio, origin, origin->type, samples, lanes);
}

static AudioValue audio_mir_emit_array_control_values(
    AudioCompileCtx *audio, Ast *origin, AudioValue array,
    const AudioValue *controls, size_t control_count, const char *kernel_symbol,
    const char *state_name, size_t state_size, size_t state_align,
    uint64_t control_expand_mask) {
  if (!audio || !origin || !controls || control_count == 0 || !kernel_symbol ||
      (state_size && !state_name)) {
    return AUDIO_VALUE_NULL;
  }

  AudioMirArrayParts parts = {0};
  if (!audio_mir_extract_array_parts(audio, origin, array, &parts)) {
    return AUDIO_VALUE_NULL;
  }

  AudioMirKernelArgLanes *control_args =
      mir_arena_alloc(audio->arena, sizeof(*control_args) * control_count,
                      __alignof__(AudioMirKernelArgLanes));
  int lanes = 0;
  if (!control_args || !audio_mir_normalize_num_kernel_args_masked(
                           audio, origin, controls, control_args, control_count,
                           control_expand_mask, 0, &lanes)) {
    return AUDIO_VALUE_NULL;
  }
  if (lanes <= 0) {
    return AUDIO_VALUE_NULL;
  }

  MirBuilder *b = audio->kernel_builder;
  size_t param_count = 5 + control_count;
  Type **params = mir_arena_alloc(audio->arena, sizeof(*params) * param_count,
                                  __alignof__(Type *));
  if (!params) {
    return AUDIO_VALUE_NULL;
  }
  params[0] = audio->ptr_char_type;
  params[1] = &t_num;
  params[2] = &t_int;
  params[3] = &t_int;
  params[4] = audio->ptr_double_type;
  for (size_t i = 0; i < control_count; ++i) {
    params[5 + i] = &t_num;
  }

  Type *kernel_type =
      audio_mir_fn_type(audio->arena, params, param_count, &t_num);
  MirValueId kernel_fn =
      audio_mir_extern_ref(b, kernel_symbol, kernel_type, origin);
  if (!kernel_type || kernel_fn == MIR_NO_VALUE) {
    return AUDIO_VALUE_NULL;
  }

  MirValueId *samples =
      lanes > 1 ? audio_mir_alloc_lane_values(audio, lanes) : NULL;
  if (lanes > 1 && !samples) {
    return AUDIO_VALUE_NULL;
  }

  for (int lane = 0; lane < lanes; ++lane) {
    MirValueId state_ptr = audio->state_param;
    if (state_size) {
      const char *slot_name =
          lanes > 1 ? mir_arena_printf(audio->arena, "%s.%d", state_name, lane)
                    : state_name;
      AudioStateSlot *slot = audio_mir_reserve_state_block(
          audio, state_size, state_align, slot_name);
      if (!slot) {
        return AUDIO_VALUE_NULL;
      }
      state_ptr = audio_mir_state_slot_ptr(
          audio, b, origin, audio->state_param, slot->offset, &t_char);
    } else if (state_ptr == MIR_NO_VALUE) {
      state_ptr = mir_const_undef(b, audio->ptr_char_type, origin);
    }
    if (state_ptr == MIR_NO_VALUE) {
      return AUDIO_VALUE_NULL;
    }

    MirValueId call_args[param_count];
    call_args[0] = state_ptr;
    call_args[1] = audio->spf_param;
    call_args[2] = parts.size;
    call_args[3] = parts.offset;
    call_args[4] = parts.data;
    for (size_t i = 0; i < control_count; ++i) {
      call_args[5 + i] = control_args[i].values[lane];
    }

    MirValueId sample = mir_call_value(b, &t_num, origin, kernel_fn,
                                       kernel_type, call_args, param_count);
    if (sample == MIR_NO_VALUE) {
      return AUDIO_VALUE_NULL;
    }
    if (lanes == 1) {
      return audio_mir_value(&t_num, sample, 1);
    }
    samples[lane] = sample;
  }

  return audio_mir_multi_value(audio, origin, origin->type, samples, lanes);
}

static bool audio_mir_grains_max_grains(AudioCompileCtx *audio,
                                        AudioValue value, const char *name,
                                        int *out_max_grains) {
  if (!audio || !out_max_grains || audio_mir_value_lane_count(value) != 1) {
    fprintf(stderr, "Error: %s expects a constant scalar max grain count\n",
            name ? name : "grains");
    return false;
  }

  int max_grains = 0;
  if (!audio_mir_value_const_int(audio, value.value, &max_grains)) {
    fprintf(stderr, "Error: %s expects a constant integer max grain count\n",
            name ? name : "grains");
    return false;
  }
  if (max_grains <= 0) {
    fprintf(stderr, "Error: %s max grain count must be > 0\n",
            name ? name : "grains");
    return false;
  }

  *out_max_grains = max_grains;
  return true;
}

static bool audio_mir_grains_state_size(int max_grains, size_t *out_size) {
  if (max_grains <= 0 || !out_size) {
    return false;
  }

  const size_t header = sizeof(GrainOscState);
  const size_t per_grain = (sizeof(double) * 5) + sizeof(int32_t);
  size_t grain_count = (size_t)max_grains;
  if (grain_count > (SIZE_MAX - header) / per_grain) {
    return false;
  }

  size_t size = header + (grain_count * per_grain);
  *out_size = audio_mir_align_up(size, 8);
  return true;
}

static AudioValue audio_mir_emit_grains_values(
    AudioCompileCtx *audio, Ast *origin, AudioValue max_grains_value,
    AudioValue buffer, AudioValue rate, AudioValue position, AudioValue width,
    AudioValue trig, const char *kernel_symbol, uint64_t control_expand_mask) {
  if (!kernel_symbol) {
    return AUDIO_VALUE_NULL;
  }

  int max_grains = 0;
  if (!audio_mir_grains_max_grains(audio, max_grains_value, "grains",
                                   &max_grains)) {
    return AUDIO_VALUE_NULL;
  }

  size_t state_size = 0;
  if (!audio_mir_grains_state_size(max_grains, &state_size) ||
      state_size > (size_t)INT_MAX) {
    fprintf(stderr, "Error: grains state is too large\n");
    return AUDIO_VALUE_NULL;
  }

  AudioMirArrayParts source = {0};
  if (!audio_mir_extract_array_parts(audio, origin, buffer, &source)) {
    return AUDIO_VALUE_NULL;
  }

  AudioValue controls[] = {rate, position, width, trig};
  AudioMirKernelArgLanes control_args[4];
  int lanes = 0;
  if (!audio_mir_normalize_num_kernel_args_masked(
          audio, origin, controls, control_args, 4, control_expand_mask, 0,
          &lanes)) {
    return AUDIO_VALUE_NULL;
  }
  if (lanes <= 0) {
    return AUDIO_VALUE_NULL;
  }

  MirBuilder *b = audio->kernel_builder;
  Type *params[] = {audio->ptr_char_type,   &t_num, &t_int, &t_int, &t_int,
                    audio->ptr_double_type, &t_num, &t_num, &t_num, &t_num};
  Type *kernel_type = audio_mir_fn_type(
      audio->arena, params, sizeof(params) / sizeof(params[0]), &t_num);
  MirValueId kernel_fn =
      audio_mir_extern_ref(b, kernel_symbol, kernel_type, origin);
  if (!kernel_type || kernel_fn == MIR_NO_VALUE) {
    return AUDIO_VALUE_NULL;
  }

  MirValueId *samples =
      lanes > 1 ? audio_mir_alloc_lane_values(audio, lanes) : NULL;
  if (lanes > 1 && !samples) {
    return AUDIO_VALUE_NULL;
  }

  for (int lane = 0; lane < lanes; lane++) {
    const char *slot_name =
        lanes > 1 ? mir_arena_printf(audio->arena, "grains.state.%d", lane)
                  : "grains.state";
    AudioStateSlot *slot =
        audio_mir_reserve_state_block(audio, state_size, 8, slot_name);
    if (!slot) {
      return AUDIO_VALUE_NULL;
    }
    MirValueId state_ptr = audio_mir_state_slot_ptr(
        audio, b, origin, audio->state_param, slot->offset, &t_char);
    if (state_ptr == MIR_NO_VALUE) {
      return AUDIO_VALUE_NULL;
    }

    MirValueId call_args[] = {state_ptr,
                              audio->spf_param,
                              mir_const_int(b, &t_int, origin, max_grains),
                              source.size,
                              source.offset,
                              source.data,
                              control_args[0].values[lane],
                              control_args[1].values[lane],
                              control_args[2].values[lane],
                              control_args[3].values[lane]};
    MirValueId sample =
        mir_call_value(b, &t_num, origin, kernel_fn, kernel_type, call_args,
                       sizeof(call_args) / sizeof(call_args[0]));
    if (sample == MIR_NO_VALUE) {
      return AUDIO_VALUE_NULL;
    }
    if (lanes == 1) {
      return audio_mir_value(&t_num, sample, 1);
    }
    samples[lane] = sample;
  }

  return audio_mir_multi_value(audio, origin, origin->type, samples, lanes);
}

static AudioValue audio_mir_emit_grains_env_values(
    AudioCompileCtx *audio, Ast *origin, AudioValue max_grains_value,
    AudioValue buffer, AudioValue env_buffer, AudioValue rate,
    AudioValue position, AudioValue width, AudioValue trig,
    const char *kernel_symbol, uint64_t control_expand_mask) {
  if (!kernel_symbol) {
    return AUDIO_VALUE_NULL;
  }

  int max_grains = 0;
  if (!audio_mir_grains_max_grains(audio, max_grains_value, "grains_env",
                                   &max_grains)) {
    return AUDIO_VALUE_NULL;
  }

  size_t state_size = 0;
  if (!audio_mir_grains_state_size(max_grains, &state_size) ||
      state_size > (size_t)INT_MAX) {
    fprintf(stderr, "Error: grains_env state is too large\n");
    return AUDIO_VALUE_NULL;
  }

  AudioMirArrayParts source = {0};
  AudioMirArrayParts envelope = {0};
  if (!audio_mir_extract_array_parts(audio, origin, buffer, &source) ||
      !audio_mir_extract_array_parts(audio, origin, env_buffer, &envelope)) {
    return AUDIO_VALUE_NULL;
  }

  AudioValue controls[] = {rate, position, width, trig};
  AudioMirKernelArgLanes control_args[4];
  int lanes = 0;
  if (!audio_mir_normalize_num_kernel_args_masked(
          audio, origin, controls, control_args, 4, control_expand_mask, 0,
          &lanes)) {
    return AUDIO_VALUE_NULL;
  }
  if (lanes <= 0) {
    return AUDIO_VALUE_NULL;
  }

  MirBuilder *b = audio->kernel_builder;
  Type *params[] = {audio->ptr_char_type,
                    &t_num,
                    &t_int,
                    &t_int,
                    &t_int,
                    audio->ptr_double_type,
                    &t_int,
                    &t_int,
                    audio->ptr_double_type,
                    &t_num,
                    &t_num,
                    &t_num,
                    &t_num};
  Type *kernel_type = audio_mir_fn_type(
      audio->arena, params, sizeof(params) / sizeof(params[0]), &t_num);
  MirValueId kernel_fn =
      audio_mir_extern_ref(b, kernel_symbol, kernel_type, origin);
  if (!kernel_type || kernel_fn == MIR_NO_VALUE) {
    return AUDIO_VALUE_NULL;
  }

  MirValueId *samples =
      lanes > 1 ? audio_mir_alloc_lane_values(audio, lanes) : NULL;
  if (lanes > 1 && !samples) {
    return AUDIO_VALUE_NULL;
  }

  for (int lane = 0; lane < lanes; lane++) {
    const char *slot_name =
        lanes > 1 ? mir_arena_printf(audio->arena, "grains_env.state.%d", lane)
                  : "grains_env.state";
    AudioStateSlot *slot =
        audio_mir_reserve_state_block(audio, state_size, 8, slot_name);
    if (!slot) {
      return AUDIO_VALUE_NULL;
    }
    MirValueId state_ptr = audio_mir_state_slot_ptr(
        audio, b, origin, audio->state_param, slot->offset, &t_char);
    if (state_ptr == MIR_NO_VALUE) {
      return AUDIO_VALUE_NULL;
    }

    MirValueId call_args[] = {state_ptr,
                              audio->spf_param,
                              mir_const_int(b, &t_int, origin, max_grains),
                              source.size,
                              source.offset,
                              source.data,
                              envelope.size,
                              envelope.offset,
                              envelope.data,
                              control_args[0].values[lane],
                              control_args[1].values[lane],
                              control_args[2].values[lane],
                              control_args[3].values[lane]};
    MirValueId sample =
        mir_call_value(b, &t_num, origin, kernel_fn, kernel_type, call_args,
                       sizeof(call_args) / sizeof(call_args[0]));
    if (sample == MIR_NO_VALUE) {
      return AUDIO_VALUE_NULL;
    }
    if (lanes == 1) {
      return audio_mir_value(&t_num, sample, 1);
    }
    samples[lane] = sample;
  }

  return audio_mir_multi_value(audio, origin, origin->type, samples, lanes);
}

static AudioValue audio_mir_emit_array_of_buf_value(AudioCompileCtx *audio,
                                                    Ast *origin,
                                                    AudioValue node_value) {
  if (!audio || node_value.value == MIR_NO_VALUE) {
    return AUDIO_VALUE_NULL;
  }

  MirBuilder *b = audio->kernel_builder;
  Type *node_type = node_value.type ? node_value.type : &t_ptr;
  MirValueId node =
      audio_mir_value_as_node(b, origin, node_value.value, node_type);

  Type *size_params[] = {&t_ptr};
  Type *size_type =
      audio_mir_fn_type(audio->arena, size_params,
                        sizeof(size_params) / sizeof(size_params[0]), &t_int);
  MirValueId size_fn =
      audio_mir_extern_ref(b, "ylc_audio_bufsize", size_type, origin);
  MirValueId size = mir_call_value(b, &t_int, origin, size_fn, size_type,
                                   (MirValueId[]){node}, 1);

  Type *data_params[] = {&t_ptr};
  Type *data_type = audio_mir_fn_type(
      audio->arena, data_params, sizeof(data_params) / sizeof(data_params[0]),
      audio->ptr_double_type);
  MirValueId data_fn =
      audio_mir_extern_ref(b, "ylc_get_output_buf", data_type, origin);
  MirValueId data = mir_call_value(b, audio->ptr_double_type, origin, data_fn,
                                   data_type, (MirValueId[]){node}, 1);
  if (size == MIR_NO_VALUE || data == MIR_NO_VALUE) {
    return AUDIO_VALUE_NULL;
  }

  MirValueIdVec fields = {0};
  mir_value_id_vec_push(audio->arena, &fields, size);
  mir_value_id_vec_push(audio->arena, &fields,
                        mir_const_int(b, &t_int, origin, 0));
  mir_value_id_vec_push(audio->arena, &fields, data);
  MirValueId array = mir_tuple(b, origin->type ? origin->type : node_value.type,
                               origin, fields);
  return audio_mir_value(origin->type ? origin->type : node_value.type, array,
                         1);
}

static AudioValue audio_mir_emit_bufsize_value(AudioCompileCtx *audio,
                                               Ast *origin,
                                               AudioValue node_value) {
  if (!audio || node_value.value == MIR_NO_VALUE) {
    return AUDIO_VALUE_NULL;
  }

  MirBuilder *b = audio->kernel_builder;
  Type *node_type = node_value.type ? node_value.type : &t_ptr;
  MirValueId node =
      audio_mir_value_as_node(b, origin, node_value.value, node_type);
  Type *params[] = {&t_ptr};
  Type *type = audio_mir_fn_type(audio->arena, params,
                                 sizeof(params) / sizeof(params[0]), &t_int);
  MirValueId fn = audio_mir_extern_ref(b, "ylc_audio_bufsize", type, origin);
  MirValueId size =
      mir_call_value(b, &t_int, origin, fn, type, (MirValueId[]){node}, 1);
  return audio_mir_value(&t_int, size, 1);
}

typedef struct AudioBuiltinArgSelection {
  const AudioValue *values;
  size_t argc;
  uint64_t lane_expand_mask;
} AudioBuiltinArgSelection;

static bool audio_builtin_select_args(AudioCompileCtx *audio,
                                      const AudioBuiltin *builtin,
                                      AudioValue *args, size_t argc,
                                      AudioBuiltinArgSelection *out) {
  if (!audio || !builtin || (argc && !args) || !out) {
    return false;
  }

  size_t kernel_argc = builtin->kernel_argc ? builtin->kernel_argc : argc;
  const bool needs_copy = builtin->arg_order || kernel_argc != argc;
  AudioValue *values =
      needs_copy
          ? mir_arena_alloc(audio->arena, sizeof(AudioValue) * kernel_argc,
                            __alignof__(AudioValue))
          : args;
  if (kernel_argc && !values) {
    return false;
  }

  uint64_t lane_expand_mask = 0;
  for (size_t i = 0; i < kernel_argc; i++) {
    size_t source_index = builtin->arg_order ? builtin->arg_order[i] : i;
    if (source_index >= argc) {
      return false;
    }
    if (needs_copy) {
      values[i] = args[source_index];
    }
    if (builtin->lane_expand_mask & audio_arg_mask(source_index)) {
      lane_expand_mask |= audio_arg_mask(i);
    }
  }

  *out = (AudioBuiltinArgSelection){
      .values = values,
      .argc = kernel_argc,
      .lane_expand_mask = lane_expand_mask,
  };
  return true;
}

static AudioValue audio_builtin_emit_num_state(const AudioBuiltin *builtin,
                                               AudioCompileCtx *audio,
                                               Ast *origin, AudioValue *args,
                                               size_t argc) {
  if (!builtin || !builtin->kernel_symbol || !builtin->state_name) {
    return AUDIO_VALUE_NULL;
  }

  AudioBuiltinArgSelection selection = {0};
  if (!audio_builtin_select_args(audio, builtin, args, argc, &selection)) {
    return AUDIO_VALUE_NULL;
  }

  return audio_mir_emit_num_state_kernel_masked(
      audio, origin, builtin->kernel_symbol, builtin->state_name,
      builtin->state_size, builtin->state_align, selection.values,
      selection.argc, selection.lane_expand_mask);
}

static AudioValue audio_builtin_emit_limiter(const AudioBuiltin *builtin,
                                             AudioCompileCtx *audio,
                                             Ast *origin, AudioValue *args,
                                             size_t argc) {
  if (!builtin || !audio || !origin || argc != 3 ||
      audio_mir_value_lane_count(args[1]) != 1) {
    return AUDIO_VALUE_NULL;
  }

  double duration = 0.0;
  if (!audio_mir_value_const_double(audio, args[1].value, &duration) ||
      !isfinite(duration) || duration <= 0.0) {
    fprintf(stderr, "audio_jit: limiter duration must be a constant > 0\n");
    return AUDIO_VALUE_NULL;
  }

  int sample_rate = ctx_sample_rate();
  if (sample_rate <= 0) {
    sample_rate = 48000;
  }
  double samples_f = ceil(duration * (double)sample_rate);
  if (!isfinite(samples_f) || samples_f > (double)INT32_MAX) {
    fprintf(stderr, "audio_jit: limiter duration is too large\n");
    return AUDIO_VALUE_NULL;
  }
  int32_t max_samples = (int32_t)(samples_f < 1.0 ? 1.0 : samples_f);
  size_t sample_bytes = (size_t)max_samples * 3 * sizeof(double);
  if (sample_bytes > SIZE_MAX - sizeof(LimiterState)) {
    fprintf(stderr, "audio_jit: limiter state is too large\n");
    return AUDIO_VALUE_NULL;
  }

  AudioValue controls[] = {args[0], args[2]};
  AudioMirKernelArgLanes lanes_args[2];
  int lanes = 0;
  if (!audio_mir_normalize_num_kernel_args_masked(
          audio, origin, controls, lanes_args, 2, AUDIO_ARG_MASK_ALL(2), 0,
          &lanes) ||
      lanes <= 0) {
    return AUDIO_VALUE_NULL;
  }

  MirBuilder *builder = audio->kernel_builder;
  Type *params[] = {audio->ptr_char_type, &t_num, &t_int, &t_num, &t_num};
  Type *kernel_type = audio_mir_fn_type(audio->arena, params, 5, &t_num);
  MirValueId kernel = audio_mir_extern_ref(builder, "ylc_audio_limiter_kernel",
                                           kernel_type, origin);
  if (kernel == MIR_NO_VALUE) {
    return AUDIO_VALUE_NULL;
  }

  MirValueId *samples =
      lanes > 1 ? audio_mir_alloc_lane_values(audio, lanes) : NULL;
  if (lanes > 1 && !samples) {
    return AUDIO_VALUE_NULL;
  }

  size_t state_size = sizeof(LimiterState) + sample_bytes;
  for (int lane = 0; lane < lanes; lane++) {
    const char *name =
        lanes > 1 ? mir_arena_printf(audio->arena, "limiter.state.%d", lane)
                  : "limiter.state";
    AudioStateSlot *slot =
        audio_mir_reserve_state_block(audio, state_size, 8, name);
    if (!slot) {
      return AUDIO_VALUE_NULL;
    }
    MirValueId state = audio_mir_state_slot_ptr(
        audio, builder, origin, audio->state_param, slot->offset, &t_char);
    MirValueId call_args[] = {
        state,
        audio->spf_param,
        mir_const_int(builder, &t_int, origin, max_samples),
        lanes_args[0].values[lane],
        lanes_args[1].values[lane],
    };
    MirValueId sample = mir_call_value(builder, &t_num, origin, kernel,
                                       kernel_type, call_args, 5);
    if (sample == MIR_NO_VALUE) {
      return AUDIO_VALUE_NULL;
    }
    if (lanes == 1) {
      return audio_mir_value(&t_num, sample, 1);
    }
    samples[lane] = sample;
  }

  return audio_mir_multi_value(audio, origin, origin->type, samples, lanes);
}

static AudioValue audio_builtin_emit_mixadd(const AudioBuiltin *builtin,
                                            AudioCompileCtx *audio, Ast *origin,
                                            AudioValue *args, size_t argc) {
  (void)builtin;
  if (!audio || !origin || !args || argc != 2 ||
      origin->tag != AST_APPLICATION || origin->data.AST_APPLICATION.len != 2) {
    return AUDIO_VALUE_NULL;
  }

  Ast *callback_ast = origin->data.AST_APPLICATION.args;
  AudioValue callback =
      audio_mir_callable_from_ast(audio, callback_ast, "mixadd");
  if (!audio_mir_value_is_valid(callback)) {
    fprintf(stderr, "audio_jit: mixadd callback is not audio-callable\n");
    return AUDIO_VALUE_NULL;
  }

  AudioValue applied =
      audio_mir_apply_audio_value(audio, origin, callback, args + 1, 1, NULL);
  if (!audio_mir_value_is_valid(applied)) {
    return AUDIO_VALUE_NULL;
  }

  AudioValue values[] = {args[1], applied};
  AudioMirKernelArgLanes lanes[2];
  int lane_count = 0;
  if (!audio_mir_normalize_num_kernel_args(audio, origin, values, lanes, 2,
                                           &lane_count) ||
      lane_count <= 0) {
    return AUDIO_VALUE_NULL;
  }

  MirValueId *results = audio_mir_alloc_lane_values(audio, lane_count);
  if (!results) {
    return AUDIO_VALUE_NULL;
  }
  for (int lane = 0; lane < lane_count; lane++) {
    MirValueId operands[] = {lanes[0].values[lane], lanes[1].values[lane]};
    results[lane] = mir_primitive_instr(audio->kernel_builder, MIR_OP_FADD,
                                        &t_num, origin, operands, 2);
    if (results[lane] == MIR_NO_VALUE) {
      return AUDIO_VALUE_NULL;
    }
  }

  return audio_mir_multi_value_typed(audio, origin, origin->type, &t_num,
                                     results, lane_count);
}

static int32_t audio_pitchshift_next_power_two(int64_t value) {
  int32_t result = 1;
  while ((int64_t)result < value && result <= INT32_MAX / 2) {
    result <<= 1;
  }
  return result;
}

static AudioValue audio_builtin_emit_pitchshift(const AudioBuiltin *builtin,
                                                AudioCompileCtx *audio,
                                                Ast *origin, AudioValue *args,
                                                size_t argc) {
  if (!builtin || !audio || argc != 5 ||
      audio_mir_value_lane_count(args[0]) != 1) {
    return AUDIO_VALUE_NULL;
  }

  double window = 0.0;
  if (!audio_mir_value_const_double(audio, args[0].value, &window) ||
      !isfinite(window) || window <= 0.0) {
    fprintf(stderr, "audio_jit: pitchshift window must be a constant > 0\n");
    return AUDIO_VALUE_NULL;
  }

  int sample_rate = ctx_sample_rate();
  if (sample_rate <= 0) {
    sample_rate = 48000;
  }
  double min_window = 3.0 / (double)sample_rate;
  if (window < min_window) {
    window = min_window;
  }

  double required = ceil(window * (double)sample_rate * 3.0 + 3.0) + 64.0;
  if (!isfinite(required) || required > (double)INT32_MAX) {
    fprintf(stderr, "audio_jit: pitchshift window is too large\n");
    return AUDIO_VALUE_NULL;
  }
  int32_t max_samples = audio_pitchshift_next_power_two((int64_t)required);
  if (max_samples <= 0 ||
      (size_t)max_samples >
          (SIZE_MAX - sizeof(PitchShiftState)) / sizeof(double)) {
    fprintf(stderr, "audio_jit: pitchshift state is too large\n");
    return AUDIO_VALUE_NULL;
  }

  AudioValue controls[] = {args[1], args[2], args[3], args[4]};
  AudioMirKernelArgLanes lanes_args[4];
  int lanes = 0;
  if (!audio_mir_normalize_num_kernel_args_masked(
          audio, origin, controls, lanes_args, 4, AUDIO_ARG_MASK_ALL(4), 0,
          &lanes) ||
      lanes <= 0) {
    return AUDIO_VALUE_NULL;
  }

  Type *params[] = {audio->ptr_char_type,
                    &t_num,
                    &t_int,
                    &t_num,
                    &t_num,
                    &t_num,
                    &t_num,
                    &t_num};
  Type *kernel_type = audio_mir_fn_type(audio->arena, params, 8, &t_num);
  MirValueId kernel_fn =
      audio_mir_extern_ref(audio->kernel_builder, "ylc_audio_pitchshift_kernel",
                           kernel_type, origin);
  if (kernel_fn == MIR_NO_VALUE) {
    return AUDIO_VALUE_NULL;
  }

  MirValueId *samples =
      lanes > 1 ? audio_mir_alloc_lane_values(audio, lanes) : NULL;
  if (lanes > 1 && !samples) {
    return AUDIO_VALUE_NULL;
  }
  for (int lane = 0; lane < lanes; lane++) {
    const char *name =
        lanes > 1 ? mir_arena_printf(audio->arena, "pitchshift.state.%d", lane)
                  : "pitchshift.state";
    size_t state_size =
        sizeof(PitchShiftState) + (size_t)max_samples * sizeof(double);
    AudioStateSlot *slot =
        audio_mir_reserve_state_block(audio, state_size, 8, name);
    if (!slot) {
      return AUDIO_VALUE_NULL;
    }
    MirValueId state =
        audio_mir_state_slot_ptr(audio, audio->kernel_builder, origin,
                                 audio->state_param, slot->offset, &t_char);
    MirValueId call_args[] = {
        state,
        audio->spf_param,
        mir_const_int(audio->kernel_builder, &t_int, origin, max_samples),
        args[0].value,
        lanes_args[0].values[lane],
        lanes_args[1].values[lane],
        lanes_args[2].values[lane],
        lanes_args[3].values[lane],
    };
    MirValueId sample = mir_call_value(audio->kernel_builder, &t_num, origin,
                                       kernel_fn, kernel_type, call_args, 8);
    if (sample == MIR_NO_VALUE) {
      return AUDIO_VALUE_NULL;
    }
    if (lanes == 1) {
      return audio_mir_value(&t_num, sample, 1);
    }
    samples[lane] = sample;
  }
  return audio_mir_multi_value(audio, origin, origin->type, samples, lanes);
}

static AudioValue audio_builtin_emit_num_stateless(const AudioBuiltin *builtin,
                                                   AudioCompileCtx *audio,
                                                   Ast *origin,
                                                   AudioValue *args,
                                                   size_t argc) {
  if (!builtin || !builtin->kernel_symbol) {
    return AUDIO_VALUE_NULL;
  }

  AudioBuiltinArgSelection selection = {0};
  if (!audio_builtin_select_args(audio, builtin, args, argc, &selection)) {
    return AUDIO_VALUE_NULL;
  }

  return audio_mir_emit_num_stateless_kernel_masked(
      audio, origin, builtin->kernel_symbol, selection.values, selection.argc,
      selection.lane_expand_mask);
}

static AudioValue audio_builtin_emit_trig(const AudioBuiltin *builtin,
                                          AudioCompileCtx *audio, Ast *origin,
                                          AudioValue *args, size_t argc) {
  return argc == 1 ? audio_mir_emit_trig_value(audio, origin, args[0])
                   : AUDIO_VALUE_NULL;
}

static AudioValue audio_builtin_emit_trig_retrig(const AudioBuiltin *builtin,
                                                 AudioCompileCtx *audio,
                                                 Ast *origin, AudioValue *args,
                                                 size_t argc) {
  return argc == 2
             ? audio_mir_emit_trig_retrig_value(audio, origin, args[0], args[1])
             : AUDIO_VALUE_NULL;
}

static AudioValue audio_builtin_emit_kill_on_end(const AudioBuiltin *builtin,
                                                 AudioCompileCtx *audio,
                                                 Ast *origin, AudioValue *args,
                                                 size_t argc) {
  return argc == 1 ? audio_mir_emit_kill_on_end_value(audio, origin, args[0])
                   : AUDIO_VALUE_NULL;
}

static AudioValue audio_builtin_emit_tabread(const AudioBuiltin *builtin,
                                             AudioCompileCtx *audio,
                                             Ast *origin, AudioValue *args,
                                             size_t argc) {
  return argc == 2 ? audio_mir_emit_tabread_values(
                         audio, origin, args[0], args[1],
                         builtin ? builtin->kernel_symbol : NULL)
                   : AUDIO_VALUE_NULL;
}

static AudioValue audio_builtin_emit_tabread_samp(const AudioBuiltin *builtin,
                                                  AudioCompileCtx *audio,
                                                  Ast *origin, AudioValue *args,
                                                  size_t argc) {
  return argc == 2 ? audio_mir_emit_tabread_values(
                         audio, origin, args[0], args[1],
                         builtin ? builtin->kernel_symbol : NULL)
                   : AUDIO_VALUE_NULL;
}

/* Resource arguments remain pointer-valued across lane expansion. */
static AudioValue emit_sf_play(const AudioBuiltin *builtin,
                               AudioCompileCtx *audio, Ast *origin,
                               AudioValue *args, size_t argc) {
  if (!builtin) {
    return AUDIO_VALUE_NULL;
  }
  const int control_count = builtin->source_argc - 1;
  if (argc != (size_t)control_count + 1 || !is_buffer_ref(args[0].type)) {
    return AUDIO_VALUE_NULL;
  }
  const bool stereo = strcmp(builtin->name, SF_PLAY2) == 0 ||
                      strcmp(builtin->name, SF_PLAY_LOOP2) == 0 ||
                      strcmp(builtin->name, SF_PLAY_LOOP_XFADE2) == 0;
  const int output_channels = stereo ? SF_PLAY_CHANNELS : 0;
  enum { max_controls = 6, max_args = max_controls + 4 };
  AudioMirKernelArgLanes controls[max_controls];
  int lanes = 0;
  if (!audio_mir_normalize_num_kernel_args_masked(
          audio, origin, args + 1, controls, control_count,
          AUDIO_ARG_MASK_ALL(control_count), output_channels, &lanes)) {
    return AUDIO_VALUE_NULL;
  }

  MirBuilder *b = audio->kernel_builder;
  Type *params[max_args] = {audio->ptr_double_type, &t_num, args[0].type};
  for (int control = 0; control < control_count; control++) {
    params[3 + control] = &t_num;
  }
  const size_t kernel_argc = (size_t)control_count + 4;
  params[kernel_argc - 1] = &t_int;
  Type *type = audio_mir_fn_type(audio->arena, params, kernel_argc, &t_num);
  MirValueId kernel =
      audio_mir_extern_ref(b, builtin->kernel_symbol, type, origin);
  MirValueId *samples = audio_mir_alloc_lane_values(audio, lanes);
  for (int lane = 0; lane < lanes; lane++) {
    AudioStateSlot *slot = audio_mir_reserve_state_slot(
        audio, &t_num, sizeof(BufplayState), __alignof__(BufplayState),
        builtin->state_name);
    if (!slot || !samples) {
      return AUDIO_VALUE_NULL;
    }
    MirValueId state = audio_mir_state_slot_ptr(
        audio, b, origin, audio->state_param, slot->offset, &t_num);
    MirValueId call_args[max_args] = {state, audio->spf_param, args[0].value};
    for (int control = 0; control < control_count; control++) {
      call_args[3 + control] = controls[control].values[lane];
    }
    call_args[kernel_argc - 1] =
        mir_const_int(b, &t_int, origin, output_channels ? lane : SF_PLAY_MIX);
    samples[lane] =
        mir_call_value(b, &t_num, origin, kernel, type, call_args, kernel_argc);
  }
  return lanes == 1 ? audio_mir_value(&t_num, samples[0], 1)
                    : audio_mir_multi_value(audio, origin, origin->type,
                                            samples, lanes);
}

static AudioValue audio_builtin_emit_bufplay(const AudioBuiltin *builtin,
                                             AudioCompileCtx *audio,
                                             Ast *origin, AudioValue *args,
                                             size_t argc) {
  if (!builtin || argc != 4) {
    return AUDIO_VALUE_NULL;
  }

  uint64_t control_mask = 0;
  if (builtin->lane_expand_mask & AUDIO_ARG_MASK(1)) {
    control_mask |= AUDIO_ARG_MASK(0);
  }
  if (builtin->lane_expand_mask & AUDIO_ARG_MASK(2)) {
    control_mask |= AUDIO_ARG_MASK(1);
  }
  if (builtin->lane_expand_mask & AUDIO_ARG_MASK(3)) {
    control_mask |= AUDIO_ARG_MASK(2);
  }

  return audio_mir_emit_bufplay_values(audio, origin, args[0], args[1], args[2],
                                       args[3], builtin->kernel_symbol,
                                       control_mask);
}

static AudioValue audio_builtin_emit_mbufplay(const AudioBuiltin *builtin,
                                              AudioCompileCtx *audio,
                                              Ast *origin, AudioValue *args,
                                              size_t argc) {
  if (!builtin || argc != 5) {
    return AUDIO_VALUE_NULL;
  }

  uint64_t control_mask = 0;
  if (builtin->lane_expand_mask & AUDIO_ARG_MASK(2)) {
    control_mask |= AUDIO_ARG_MASK(0);
  }
  if (builtin->lane_expand_mask & AUDIO_ARG_MASK(3)) {
    control_mask |= AUDIO_ARG_MASK(1);
  }
  if (builtin->lane_expand_mask & AUDIO_ARG_MASK(4)) {
    control_mask |= AUDIO_ARG_MASK(2);
  }

  return audio_mir_emit_mbufplay_values(audio, origin, args[0], args[1],
                                        args[2], args[3], args[4],
                                        builtin->kernel_symbol, control_mask);
}

static AudioValue audio_builtin_emit_delay_line(const AudioBuiltin *builtin,
                                                AudioCompileCtx *audio,
                                                Ast *origin, AudioValue *args,
                                                size_t argc) {
  if (!builtin || argc != 4) {
    return AUDIO_VALUE_NULL;
  }

  uint64_t control_mask = 0;
  if (builtin->lane_expand_mask & AUDIO_ARG_MASK(0)) {
    control_mask |= AUDIO_ARG_MASK(0);
  }
  if (builtin->lane_expand_mask & AUDIO_ARG_MASK(2)) {
    control_mask |= AUDIO_ARG_MASK(1);
  }
  if (builtin->lane_expand_mask & AUDIO_ARG_MASK(3)) {
    control_mask |= AUDIO_ARG_MASK(2);
  }

  return audio_mir_emit_delay_line_values(
      audio, origin, args[0], args[1], args[2], args[3], builtin->kernel_symbol,
      builtin->state_name, control_mask);
}

static AudioValue audio_builtin_emit_delay(const AudioBuiltin *builtin,
                                           AudioCompileCtx *audio, Ast *origin,
                                           AudioValue *args, size_t argc) {
  if (!builtin || argc != 3) {
    return AUDIO_VALUE_NULL;
  }

  uint64_t control_mask = 0;
  if (builtin->lane_expand_mask & AUDIO_ARG_MASK(0)) {
    control_mask |= AUDIO_ARG_MASK(0);
  }
  if (builtin->lane_expand_mask & AUDIO_ARG_MASK(2)) {
    control_mask |= AUDIO_ARG_MASK(2);
  }

  AudioValue no_feedback = audio_mir_value(
      &t_num, mir_const_double(audio->kernel_builder, &t_num, origin, 0.0), 1);
  return audio_mir_emit_delay_line_values(
      audio, origin, args[0], args[1], no_feedback, args[2],
      builtin->kernel_symbol, builtin->state_name, control_mask);
}

static AudioValue audio_builtin_emit_array_trigger(const AudioBuiltin *builtin,
                                                   AudioCompileCtx *audio,
                                                   Ast *origin,
                                                   AudioValue *args,
                                                   size_t argc) {
  if (!builtin || argc != 2) {
    return AUDIO_VALUE_NULL;
  }

  uint64_t trig_mask =
      (builtin->lane_expand_mask & AUDIO_ARG_MASK(1)) ? AUDIO_ARG_MASK(0) : 0;
  return audio_mir_emit_array_trigger_values(
      audio, origin, args[0], args[1], builtin->kernel_symbol,
      builtin->state_name, builtin->state_size, builtin->state_align,
      trig_mask);
}

static AudioValue audio_builtin_emit_adsr_array(const AudioBuiltin *builtin,
                                                AudioCompileCtx *audio,
                                                Ast *origin, AudioValue *args,
                                                size_t argc) {
  if (!builtin || argc != 2) {
    return AUDIO_VALUE_NULL;
  }

  uint64_t control_mask =
      (builtin->lane_expand_mask & AUDIO_ARG_MASK(1)) ? AUDIO_ARG_MASK(0) : 0;
  AudioValue controls[] = {args[1]};
  return audio_mir_emit_array_control_values(
      audio, origin, args[0], controls, 1, builtin->kernel_symbol,
      builtin->state_name, builtin->state_size, builtin->state_align,
      control_mask);
}

static AudioValue emit_array_controls(const AudioBuiltin *builtin,
                                      AudioCompileCtx *audio, Ast *origin,
                                      AudioValue *args, size_t argc) {
  if (!builtin || argc != (size_t)builtin->source_argc || argc < 2) {
    return AUDIO_VALUE_NULL;
  }

  // The shared array occupies argument zero, before the lane controls.
  return audio_mir_emit_array_control_values(
      audio, origin, args[0], args + 1, argc - 1, builtin->kernel_symbol,
      builtin->state_name, builtin->state_size, builtin->state_align,
      builtin->lane_expand_mask >> 1);
}

static AudioValue audio_builtin_emit_list_env(const AudioBuiltin *builtin,
                                              AudioCompileCtx *audio,
                                              Ast *origin, AudioValue *args,
                                              size_t argc) {
  if (!builtin || !audio || !origin || argc != 3 ||
      audio_mir_value_lane_count(args[0]) != 1) {
    return AUDIO_VALUE_NULL;
  }

  uint64_t control_mask = 0;
  if (builtin->lane_expand_mask & AUDIO_ARG_MASK(1)) {
    control_mask |= AUDIO_ARG_MASK(0);
  }
  if (builtin->lane_expand_mask & AUDIO_ARG_MASK(2)) {
    control_mask |= AUDIO_ARG_MASK(1);
  }

  AudioMirKernelArgLanes controls[2];
  AudioValue control_values[] = {args[1], args[2]};
  int lanes = 0;
  if (!audio_mir_normalize_num_kernel_args_masked(audio, origin, control_values,
                                                  controls, 2, control_mask, 0,
                                                  &lanes) ||
      lanes <= 0) {
    return AUDIO_VALUE_NULL;
  }

  MirBuilder *b = audio->kernel_builder;
  Type *params[] = {audio->ptr_char_type, &t_num, audio->ptr_char_type, &t_num,
                    &t_num};
  Type *kernel_type = audio_mir_fn_type(audio->arena, params, 5, &t_num);
  MirValueId kernel_fn =
      audio_mir_extern_ref(b, builtin->kernel_symbol, kernel_type, origin);
  if (kernel_fn == MIR_NO_VALUE) {
    return AUDIO_VALUE_NULL;
  }

  MirValueId list = audio_mir_value_lane(args[0], 0);
  list = audio_mir_cast_if_needed(b, origin, list, args[0].type,
                                  audio->ptr_char_type);
  if (list == MIR_NO_VALUE) {
    return AUDIO_VALUE_NULL;
  }

  MirValueId *samples =
      lanes > 1 ? audio_mir_alloc_lane_values(audio, lanes) : NULL;
  if (lanes > 1 && !samples) {
    return AUDIO_VALUE_NULL;
  }
  for (int lane = 0; lane < lanes; lane++) {
    const char *slot_name =
        lanes > 1
            ? mir_arena_printf(audio->arena, "%s.%d", builtin->state_name, lane)
            : builtin->state_name;
    AudioStateSlot *slot = audio_mir_reserve_state_block(
        audio, builtin->state_size, builtin->state_align, slot_name);
    if (!slot) {
      return AUDIO_VALUE_NULL;
    }
    MirValueId state = audio_mir_state_slot_ptr(
        audio, b, origin, audio->state_param, slot->offset, &t_char);
    MirValueId call_args[] = {state, audio->spf_param, list,
                              controls[0].values[lane],
                              controls[1].values[lane]};
    MirValueId sample =
        mir_call_value(b, &t_num, origin, kernel_fn, kernel_type, call_args, 5);
    if (sample == MIR_NO_VALUE) {
      return AUDIO_VALUE_NULL;
    }
    if (lanes == 1) {
      return audio_mir_value(&t_num, sample, 1);
    }
    samples[lane] = sample;
  }
  return audio_mir_multi_value(audio, origin, origin->type, samples, lanes);
}

static AudioValue audio_builtin_emit_grains(const AudioBuiltin *builtin,
                                            AudioCompileCtx *audio, Ast *origin,
                                            AudioValue *args, size_t argc) {
  if (!builtin || argc != 6) {
    return AUDIO_VALUE_NULL;
  }

  uint64_t control_mask = 0;
  for (size_t i = 2; i < 6; i++) {
    if (builtin->lane_expand_mask & AUDIO_ARG_MASK(i)) {
      control_mask |= AUDIO_ARG_MASK(i - 2);
    }
  }

  return audio_mir_emit_grains_values(audio, origin, args[0], args[1], args[2],
                                      args[3], args[4], args[5],
                                      builtin->kernel_symbol, control_mask);
}

static AudioValue audio_builtin_emit_grains_env(const AudioBuiltin *builtin,
                                                AudioCompileCtx *audio,
                                                Ast *origin, AudioValue *args,
                                                size_t argc) {
  if (!builtin || argc != 7) {
    return AUDIO_VALUE_NULL;
  }

  uint64_t control_mask = 0;
  for (size_t i = 3; i < 7; i++) {
    if (builtin->lane_expand_mask & AUDIO_ARG_MASK(i)) {
      control_mask |= AUDIO_ARG_MASK(i - 3);
    }
  }

  return audio_mir_emit_grains_env_values(
      audio, origin, args[0], args[1], args[2], args[3], args[4], args[5],
      args[6], builtin->kernel_symbol, control_mask);
}

static AudioValue audio_builtin_emit_array_of_buf(const AudioBuiltin *builtin,
                                                  AudioCompileCtx *audio,
                                                  Ast *origin, AudioValue *args,
                                                  size_t argc) {
  (void)builtin;
  return argc == 1 ? audio_mir_emit_array_of_buf_value(audio, origin, args[0])
                   : AUDIO_VALUE_NULL;
}

static AudioValue audio_builtin_emit_bufsize(const AudioBuiltin *builtin,
                                             AudioCompileCtx *audio,
                                             Ast *origin, AudioValue *args,
                                             size_t argc) {
  (void)builtin;
  return argc == 1 ? audio_mir_emit_bufsize_value(audio, origin, args[0])
                   : AUDIO_VALUE_NULL;
}

/* mix N signal  -- down/up-mix a multi-lane signal into N output channels.

   `N` (args[0]) is a compile-time Int giving the output channel count. `signal`
   (args[1]) has L lanes (L >= 1). The L input lanes are grouped into N output
   channels and summed: output channel o gets the sum of input lanes in the
   range [o*L/N, (o+1)*L/N) (chunked distribution), so a 3-lane signal mixed to
   2 channels maps lanes {0} -> ch0, {1,2} -> ch1.

   This is pure MIR glue (no C kernel, no state): each output lane is a running
   FADD over its assigned input lanes. Output lane count = N. */
static AudioValue audio_builtin_emit_mix(const AudioBuiltin *builtin,
                                         AudioCompileCtx *audio, Ast *origin,
                                         AudioValue *args, size_t argc) {
  (void)builtin;
  if (!audio || !origin || argc != 2 || !args) {
    return AUDIO_VALUE_NULL;
  }

  int n = 0;
  if (!audio_mir_value_const_int(audio, args[0].value, &n) || n <= 0) {
    return AUDIO_VALUE_NULL;
  }

  int in_lanes = audio_mir_value_lane_count(args[1]);
  if (in_lanes <= 0) {
    in_lanes = 1;
  }

  MirBuilder *b = audio->kernel_builder;
  MirValueId *out = audio_mir_alloc_lane_values(audio, n);
  if (!out) {
    return AUDIO_VALUE_NULL;
  }

  for (int o = 0; o < n; o++) {
    int start = (int)(((int64_t)o * in_lanes) / n);
    int end = (int)(((int64_t)(o + 1) * in_lanes) / n);
    if (end <= start) {
      end = start + 1;
    }
    if (end > in_lanes) {
      end = in_lanes;
    }

    MirValueId acc =
        audio_mir_num_lane(audio, origin, args[1], start % in_lanes);
    for (int li = start + 1; li < end; li++) {
      MirValueId v = audio_mir_num_lane(audio, origin, args[1], li % in_lanes);
      MirValueId operands[] = {acc, v};
      acc = mir_primitive_instr(b, MIR_OP_FADD, &t_num, origin, operands, 2);
      if (acc == MIR_NO_VALUE) {
        return AUDIO_VALUE_NULL;
      }
    }
    out[o] = acc;
  }

  return audio_mir_multi_value_typed(audio, origin, origin->type, &t_num, out,
                                     n);
}

static AudioValue audio_builtin_emit_sum(const AudioBuiltin *builtin,
                                         AudioCompileCtx *audio, Ast *origin,
                                         AudioValue *args, size_t argc) {
  (void)builtin;
  if (!audio || !origin || !args || argc != 1) {
    return AUDIO_VALUE_NULL;
  }

  MirValueId count = mir_const_int(audio->kernel_builder, &t_int, origin, 1);
  AudioValue mix_args[] = {
      audio_mir_value(&t_int, count, 1),
      args[0],
  };
  return audio_builtin_emit_mix(NULL, audio, origin, mix_args, 2);
}

/* splay N signal -- distribute every input lane across N output lanes using
   equal-power panning and SC-style level compensation. */
static AudioValue audio_builtin_emit_splay(const AudioBuiltin *builtin,
                                           AudioCompileCtx *audio, Ast *origin,
                                           AudioValue *args, size_t argc) {
  (void)builtin;
  if (!audio || !origin || argc != 2 || !args) {
    return AUDIO_VALUE_NULL;
  }

  int output_lanes = 0;
  if (!audio_mir_value_const_int(audio, args[0].value, &output_lanes) ||
      output_lanes <= 0) {
    return AUDIO_VALUE_NULL;
  }

  int input_lanes = audio_mir_value_lane_count(args[1]);
  if (input_lanes <= 0) {
    return AUDIO_VALUE_NULL;
  }

  MirBuilder *builder = audio->kernel_builder;
  MirValueId *out = audio_mir_alloc_lane_values(audio, output_lanes);
  if (!out) {
    return AUDIO_VALUE_NULL;
  }
  for (int output = 0; output < output_lanes; output++) {
    out[output] = mir_const_double(builder, &t_num, origin, 0.0);
  }

  double level = 1.0 / sqrt((double)input_lanes);
  for (int input = 0; input < input_lanes; input++) {
    double position = input_lanes == 1
                          ? 0.5 * (double)(output_lanes - 1)
                          : (double)input * (double)(output_lanes - 1) /
                                (double)(input_lanes - 1);
    int lower = (int)floor(position);
    if (lower >= output_lanes - 1) {
      lower = output_lanes - 1;
    }
    int upper = lower < output_lanes - 1 ? lower + 1 : lower;
    double fraction = position - (double)lower;
    double lower_gain = cos(fraction * (M_PI * 0.5)) * level;
    double upper_gain = sin(fraction * (M_PI * 0.5)) * level;
    MirValueId signal = audio_mir_num_lane(audio, origin, args[1], input);
    if (signal == MIR_NO_VALUE) {
      return AUDIO_VALUE_NULL;
    }

    MirValueId lower_term =
        mir_fmul(builder, &t_num, origin, signal,
                 mir_const_double(builder, &t_num, origin, lower_gain));
    out[lower] = mir_fadd(builder, &t_num, origin, out[lower], lower_term);
    if (upper != lower && upper_gain != 0.0) {
      MirValueId upper_term =
          mir_fmul(builder, &t_num, origin, signal,
                   mir_const_double(builder, &t_num, origin, upper_gain));
      out[upper] = mir_fadd(builder, &t_num, origin, out[upper], upper_term);
    }
  }

  return audio_mir_multi_value_typed(audio, origin, origin->type, &t_num, out,
                                     output_lanes);
}

/* pan N pos signal  -- distribute a mono signal across N channels.

   `N` (args[0]) is a compile-time Int (output channel count, e.g. 2 for
   stereo). `pos` (args[1]) is a Double in [0,1]: 0 = hard first channel, 1 =
   hard last channel. `signal` (args[2]) is a 1-lane mono signal.

   This lowers to a single call to the C kernel `ylc_audio_pan_kernel`, which
   does equal-power panning (cos/sin crossfade between the two channels
   bracketing pos*(N-1)) and writes all N output lanes into a buffer. The emit
   hook:
     1. reserves an N-double scratch buffer in the synth's per-node state block
        (no per-frame heap alloc; the buffer is reused every frame),
     2. emits one extern call `ylc_audio_pan_kernel(out_buf, N, pos, signal)`,
     3. loads each of the N output lanes from the buffer and assembles them
        into an N-lane tuple (the synth's multi-channel result).

   Output lane count = N. The DSP (equal-power gains, channel selection) lives
   in the precompiled `always_inline` C kernel (osc_kernels.c), inlined into
   the synth's kernel/frame functions by the LLVM optimiser. */
static AudioValue audio_builtin_emit_pan(const AudioBuiltin *builtin,
                                         AudioCompileCtx *audio, Ast *origin,
                                         AudioValue *args, size_t argc) {
  (void)builtin;
  if (!audio || !origin || argc != 3 || !args) {
    return AUDIO_VALUE_NULL;
  }

  int n = 0;
  if (!audio_mir_value_const_int(audio, args[0].value, &n) || n <= 0) {
    return AUDIO_VALUE_NULL;
  }

  MirBuilder *b = audio->kernel_builder;
  MirValueId pos = audio_mir_num_lane(audio, origin, args[1], 0);
  MirValueId signal = audio_mir_num_lane(audio, origin, args[2], 0);
  if (pos == MIR_NO_VALUE || signal == MIR_NO_VALUE) {
    return AUDIO_VALUE_NULL;
  }

  /* Reserve an N-double scratch buffer in the synth state block (reused each
     frame; zeroed at init via the state-block zero flag). */
  AudioStateSlot *slot = audio_mir_reserve_state_block(
      audio, (size_t)n * sizeof(double), __alignof__(double), "pan.out");
  if (!slot) {
    return AUDIO_VALUE_NULL;
  }
  MirValueId out_buf = audio_mir_state_slot_ptr(
      audio, b, origin, audio->state_param, slot->offset, &t_num);

  /* extern void ylc_audio_pan_kernel(double* out, int n, double pos, double
   * sig) */
  Type *params[] = {audio->ptr_double_type, &t_int, &t_num, &t_num};
  Type *kernel_type = audio_mir_fn_type(audio->arena, params, 4, &t_void);
  MirValueId kernel_fn =
      audio_mir_extern_ref(b, "ylc_audio_pan_kernel", kernel_type, origin);
  if (kernel_fn == MIR_NO_VALUE) {
    return AUDIO_VALUE_NULL;
  }

  MirValueId n_val = mir_const_int(b, &t_int, origin, n);
  MirValueId call_args[] = {out_buf, n_val, pos, signal};
  if (mir_call_value(b, &t_void, origin, kernel_fn, kernel_type, call_args,
                     4) == MIR_NO_VALUE) {
    return AUDIO_VALUE_NULL;
  }

  /* Load each output lane from the scratch buffer and build the N-lane tuple.
   */
  MirValueId *out = audio_mir_alloc_lane_values(audio, n);
  if (!out) {
    return AUDIO_VALUE_NULL;
  }
  for (int i = 0; i < n; i++) {
    MirValueId idx = mir_const_int(b, &t_int, origin, i);
    MirValueId lane_ptr =
        mir_ptr_offset(b, audio->ptr_double_type, origin, out_buf, idx);
    out[i] = mir_ptr_load(b, &t_num, origin, lane_ptr);
    if (out[i] == MIR_NO_VALUE) {
      return AUDIO_VALUE_NULL;
    }
  }

  return audio_mir_multi_value_typed(audio, origin, origin->type, &t_num, out,
                                     n);
}

static AudioValue audio_mir_emit_builtin_values(AudioCompileCtx *audio,
                                                Ast *origin, const char *name,
                                                AudioValue *args, size_t argc) {
  if (!name || (argc && !args)) {
    return AUDIO_VALUE_NULL;
  }

  const AudioBuiltin *builtin = audio_mir_find_builtin(name);
  if (!builtin || !builtin->emit) {
    return AUDIO_VALUE_NULL;
  }

  int expected_argc = audio_mir_builtin_arity(audio, name);
  if (expected_argc <= 0 || argc != (size_t)expected_argc) {
    return AUDIO_VALUE_NULL;
  }

  return builtin->emit(builtin, audio, origin, args, argc);
}

/* Partial application / currying of an audio builtin.

   When a builtin is called with fewer args than its arity (e.g.
   `sin_osc` alone, or `delay 0.1` awaiting a signal), the call is under-
   applied: it cannot emit a kernel yet (the kernel needs all its args). Instead
   this captures the lowered args into an `AudioPartialBuiltin` value
   (`AUDIO_VALUE_PARTIAL_BUILTIN`) carrying `{name, args, argc}` -- a deferred
   builtin application. No kernel/state is allocated; nothing is emitted.

   Each subsequent application (`audio_mir_apply_partial_builtin`) appends the
   new args to the captured ones; if still under-saturated it returns a further
   extended partial, otherwise it finally calls `audio_mir_emit_builtin_values`
   to lower the full, saturated kernel call. This gives normal currying
   semantics to audio builtins while keeping the emit path only ever runs on a
   fully-applied builtin. The same pattern handles `@Audio fn` synths via
   `AudioPartialSynth` (see audio_mir_make_partial_synth). */
static AudioValue audio_mir_make_partial_builtin(AudioCompileCtx *audio,
                                                 Ast *app, const char *name) {
  int arity = audio_mir_builtin_arity(audio, name);
  size_t argc = app ? app->data.AST_APPLICATION.len : 0;
  if (!audio || !app || arity <= 0 || argc >= (size_t)arity) {
    return AUDIO_VALUE_NULL;
  }

  AudioValue *args = NULL;
  bool inline_callback =
      strcmp(name, "feedback_net") == 0 || strcmp(name, "delay_proc") == 0;
  if (inline_callback) {
    args = argc ? mir_arena_alloc(audio->arena, sizeof(AudioValue) * argc,
                                  __alignof__(AudioValue))
                : NULL;
    if (argc && !args) {
      return AUDIO_VALUE_NULL;
    }
    size_t callback_index = strcmp(name, "delay_proc") == 0 ? 0 : 3;
    for (size_t i = 0; i < argc; i++) {
      if (i == callback_index) {
        args[i] = AUDIO_VALUE_NULL;
        continue;
      }
      args[i] = audio_mir_expr(audio, app->data.AST_APPLICATION.args + i);
      if (!audio_mir_value_is_valid(args[i])) {
        return AUDIO_VALUE_NULL;
      }
    }
  } else {
    args = audio_mir_lower_app_args(audio, app, &argc);
  }
  if (argc && !args) {
    return AUDIO_VALUE_NULL;
  }

  AudioPartialBuiltin *partial =
      mir_arena_alloc(audio->arena, sizeof(AudioPartialBuiltin),
                      __alignof__(AudioPartialBuiltin));
  if (!partial) {
    return AUDIO_VALUE_NULL;
  }
  *partial = (AudioPartialBuiltin){
      .name = name,
      .type = app->type,
      .argc = argc,
      .args = args,
  };
  return (AudioValue){
      .kind = AUDIO_VALUE_PARTIAL_BUILTIN,
      .type = app->type,
      .value = MIR_NO_VALUE,
      .lanes = 0,
      .vec = NULL,
      .synth = NULL,
      .partial_synth = NULL,
      .partial = partial,
  };
}

static AudioValue
audio_mir_apply_partial_builtin(AudioCompileCtx *audio, Ast *app,
                                AudioPartialBuiltin *partial) {
  if (!audio || !app || !partial || !partial->name) {
    return AUDIO_VALUE_NULL;
  }

  int arity = audio_mir_builtin_arity(audio, partial->name);
  size_t new_argc = app->data.AST_APPLICATION.len;
  size_t total_argc = partial->argc + new_argc;
  if (arity <= 0 || total_argc > (size_t)arity) {
    return AUDIO_VALUE_NULL;
  }

  AudioValue *args = mir_arena_alloc(
      audio->arena, sizeof(AudioValue) * total_argc, __alignof__(AudioValue));
  if (total_argc && !args) {
    return AUDIO_VALUE_NULL;
  }

  for (size_t i = 0; i < partial->argc; i++) {
    args[i] = partial->args[i];
  }
  for (size_t i = 0; i < new_argc; i++) {
    size_t arg_index = partial->argc + i;
    bool inline_callback = strcmp(partial->name, "feedback_net") == 0 ||
                           strcmp(partial->name, "delay_proc") == 0;
    size_t callback_index = strcmp(partial->name, "delay_proc") == 0 ? 0 : 3;
    if (inline_callback && arg_index == callback_index) {
      args[arg_index] = AUDIO_VALUE_NULL;
      continue;
    }
    args[arg_index] = audio_mir_expr(audio, app->data.AST_APPLICATION.args + i);
    if (!audio_mir_value_is_valid(args[arg_index])) {
      return AUDIO_VALUE_NULL;
    }
  }

  if (total_argc < (size_t)arity) {
    AudioPartialBuiltin *extended =
        mir_arena_alloc(audio->arena, sizeof(AudioPartialBuiltin),
                        __alignof__(AudioPartialBuiltin));
    if (!extended) {
      return AUDIO_VALUE_NULL;
    }
    *extended = (AudioPartialBuiltin){
        .name = partial->name,
        .type = app->type,
        .argc = total_argc,
        .args = args,
    };
    return (AudioValue){
        .kind = AUDIO_VALUE_PARTIAL_BUILTIN,
        .type = app->type,
        .value = MIR_NO_VALUE,
        .lanes = 0,
        .vec = NULL,
        .synth = NULL,
        .partial_synth = NULL,
        .partial = extended,
    };
  }

  return audio_mir_emit_builtin_values(audio, app, partial->name, args,
                                       total_argc);
}

/* Partial application / currying of a user `@Audio fn` synth.

   Mirrors audio_mir_make_partial_builtin for synth symbols. A synth is built
   from its fully-applied inputs (its child nodes); if applied to fewer inputs
   than `num_inputs`, capture the lowered args into an `AudioPartialSynth`
   (`AUDIO_VALUE_PARTIAL_SYNTH`) and defer construction. `audio_mir_apply_*
   extend/replay until saturated, at which point the synth bundle (ctor/init/
   kernel/frame) is actually emitted. This lets `@Audio fn`s be composed as
   first-class, curryable functions. */
static AudioValue audio_mir_make_partial_synth(AudioCompileCtx *audio, Ast *app,
                                               MirAudioSynthSymbol *synth) {
  if (!synth) {
    return AUDIO_VALUE_NULL;
  }

  size_t argc = audio_mir_application_value_arg_count(app);
  if (argc >= (size_t)synth->num_inputs) {
    return AUDIO_VALUE_NULL;
  }

  AudioValue *args = audio_mir_lower_app_args(audio, app, &argc);
  if (argc && !args) {
    return AUDIO_VALUE_NULL;
  }

  AudioPartialSynth *partial = mir_arena_alloc(
      audio->arena, sizeof(AudioPartialSynth), __alignof__(AudioPartialSynth));
  if (!partial) {
    return AUDIO_VALUE_NULL;
  }
  *partial = (AudioPartialSynth){
      .synth = synth,
      .type = app->type,
      .argc = argc,
      .args = args,
  };
  return audio_mir_partial_synth_value(app->type, partial);
}

static MirAudioSynthSymbol *
audio_mir_make_synth_symbol(MirArena *arena, MirAudioSynthBuildCtx *ctx,
                            AudioSynthScope scope) {
  if (!arena || !ctx || !ctx->name || !ctx->ctor_fn || !ctx->init_fn ||
      !ctx->kernel_fn) {
    return NULL;
  }

  MirAudioSynthSymbol *synth = mir_arena_alloc(
      arena, sizeof(MirAudioSynthSymbol), __alignof__(MirAudioSynthSymbol));
  if (!synth) {
    return NULL;
  }

  *synth = (MirAudioSynthSymbol){
      .name = ctx->name,
      .scope = scope,
      .metadata =
          {
              .id = next_synth_metadata_id++,
              .param_names = ctx->param_names,
              .count = ctx->num_inputs,
          },
      .num_inputs = ctx->num_inputs,
      .signal_count = ctx->signal_count,
      .output_lanes = ctx->output_lanes,
      .params = ctx->params,
      .param_names = ctx->param_names,
      .capture_asts = ctx->capture_asts,
      .capture_count = ctx->capture_count,
      .state_bytes = ctx->state_bytes,
      .ctor_fn = ctx->ctor_fn,
      .init_fn = ctx->init_fn,
      .kernel_fn = ctx->kernel_fn,
      .frame_fn = ctx->frame_fn,
      .block_fn = ctx->block_fn,
  };
  return synth;
}

static MirAudioSynthSymbol *audio_mir_create_local_synth(AudioCompileCtx *audio,
                                                         MirCtx *mir_ctx,
                                                         const char *local_name,
                                                         Ast *lambda) {
  if (!audio || !audio->bundle || !audio->program || !audio->arena ||
      !mir_ctx || !local_name || !lambda || lambda->tag != AST_LAMBDA) {
    return NULL;
  }

  size_t capture_count = 0;
  Ast **captures =
      audio_mir_collect_lambda_captures(audio->arena, lambda, &capture_count);
  if (capture_count > 0 && !captures) {
    return NULL;
  }

  const char *parent_name =
      audio->bundle->name ? audio->bundle->name : "audio_synth";
  const char *scoped_name =
      mir_arena_printf(audio->arena, "%s.%s", parent_name, local_name);
  MirAudioSynthBuildCtx local_ctx = {
      .program = audio->program,
      .arena = audio->arena,
      .app = lambda,
      .lambda = lambda,
      .parent_ctx = mir_ctx,
      .name = scoped_name,
      .num_inputs = audio_mir_lambda_input_count(lambda),
      .capture_asts = captures,
      .capture_count = capture_count,
      .state_bytes = 0,
  };

  if (!audio_mir_build_local_synth_functions(&local_ctx)) {
    fprintf(stderr, "audio_jit: failed to build local synth `%s`\n",
            local_name);
    return NULL;
  }

  audio_mir_emit_local_synth_stubs(&local_ctx);

  MirAudioSynthSymbol *synth =
      audio_mir_make_synth_symbol(audio->arena, &local_ctx, AUDIO_SYNTH_LOCAL);
  return synth;
}

static bool audio_mir_bind_local_synth(AudioCompileCtx *audio, MirCtx *mir_ctx,
                                       Ast *binding, Ast *lambda) {
  if (!audio || !audio->bundle || !audio->program || !audio->arena ||
      !mir_ctx || !binding || !lambda || lambda->tag != AST_LAMBDA) {
    return false;
  }
  if (binding->tag == AST_PLACEHOLDER_ID) {
    return true;
  }
  if (binding->tag != AST_IDENTIFIER || !binding->data.AST_IDENTIFIER.value) {
    return false;
  }
  if (binding->data.AST_IDENTIFIER.length == 1 &&
      binding->data.AST_IDENTIFIER.value[0] == '_') {
    return true;
  }

  const char *local_name = binding->data.AST_IDENTIFIER.value;
  MirAudioSynthSymbol *synth =
      audio_mir_create_local_synth(audio, mir_ctx, local_name, lambda);
  if (!synth) {
    return false;
  }

  return mir_ctx_bind_custom_symbol(mir_ctx, local_name, lambda->type, lambda,
                                    MirAudioSynthSymbolHandler, synth);
}

/* Build a synthetic `array_at array index` AST so that a statically-sized
   array bound to an identifier can be used as an audio HOF domain. Each
   unrolled iteration will lower the array access at runtime. */
static Ast *audio_mir_synth_array_at(AudioCompileCtx *audio, Ast *array_ast,
                                     Type *element_type, int index) {
  if (!audio || !audio->arena || !array_ast || index < 0) {
    return NULL;
  }

  Ast *app = mir_arena_alloc(audio->arena, sizeof(Ast), __alignof__(Ast));
  Ast *fn = mir_arena_alloc(audio->arena, sizeof(Ast), __alignof__(Ast));
  Ast *args = mir_arena_alloc(audio->arena, sizeof(Ast) * 2, __alignof__(Ast));
  if (!app || !fn || !args) {
    return NULL;
  }

  *fn = (Ast){.tag = AST_IDENTIFIER,
              .type = NULL,
              .data.AST_IDENTIFIER = {.value = "array_at",
                                      .length = 8,
                                      .crosses_yield_boundary = false,
                                      .is_recursive_fn_ref = false,
                                      .is_fn_param = false}};

  args[0] = *array_ast;
  args[1] =
      (Ast){.tag = AST_INT, .type = &t_int, .data.AST_INT = {.value = index}};

  *app = (Ast){.tag = AST_APPLICATION,
               .type = element_type,
               .data.AST_APPLICATION = {.function = fn,
                                        .args = args,
                                        .len = 2,
                                        .is_curried_with_constants = false}};
  return app;
}

typedef enum AudioStaticValueKind {
  AUDIO_STATIC_NONE,
  AUDIO_STATIC_INT,
  AUDIO_STATIC_DOUBLE,
  AUDIO_STATIC_TUPLE,
  AUDIO_STATIC_LIST,
  AUDIO_STATIC_ARRAY_LITERAL,
} AudioStaticValueKind;

typedef struct AudioStaticValue {
  AudioStaticValueKind kind;
  Ast *ast;
  Type *type;
  size_t len;
  struct AudioStaticValue *items;
} AudioStaticValue;

static bool audio_mir_static_eval(AudioCompileCtx *audio, Ast *ast,
                                  AudioStaticValue *out) {
  if (!audio || !audio->arena || !ast || !out) {
    return false;
  }

  *out = (AudioStaticValue){
      .kind = AUDIO_STATIC_NONE,
      .ast = ast,
      .type = ast->type,
      .len = 0,
      .items = NULL,
  };

  switch (ast->tag) {
  case AST_INT:
  case AST_UINT64:
    out->kind = AUDIO_STATIC_INT;
    return true;
  case AST_FLOAT:
  case AST_DOUBLE:
    out->kind = AUDIO_STATIC_DOUBLE;
    return true;
  case AST_IDENTIFIER: {
    /* A reference to a `let name = expr` array used as an audio HOF domain.
       Always index into the already-materialized binding via `array_at name i`
       rather than re-evaluating the element ASTs. Re-evaluating would allocate
       fresh state slots per element (e.g. duplicate `delay_line` buffers),
       decoupling the reads (array_map) from the writes (array_mapi) and
       silently breaking stateful DSP like feedback delay networks. The binding
       carries a known compile-time array size; only the count and per-element
       `array_at` accessors are needed for unrolling, not the element values. */
    const char *name = ast->data.AST_IDENTIFIER.value;
    for (AudioLocalBinding *b = audio->locals; b; b = b->next) {
      if (!b->name || strcmp(b->name, name) != 0) {
        continue;
      }
      if (b->array_size > 0) {
        Type *element_type = audio_mir_array_element_type(ast->type);
        if (!element_type) {
          return false;
        }
        int len = b->array_size;
        AudioStaticValue *items =
            len ? mir_arena_alloc(audio->arena, sizeof(AudioStaticValue) * len,
                                  __alignof__(AudioStaticValue))
                : NULL;
        if (len && !items) {
          return false;
        }
        for (int i = 0; i < len; i++) {
          Ast *element_ast =
              audio_mir_synth_array_at(audio, ast, element_type, i);
          if (!element_ast) {
            return false;
          }
          items[i] = (AudioStaticValue){
              .kind = AUDIO_STATIC_NONE,
              .ast = element_ast,
              .type = element_type,
              .len = 0,
              .items = NULL,
          };
        }
        out->kind = AUDIO_STATIC_ARRAY_LITERAL;
        out->len = (size_t)len;
        out->items = items;
        return true;
      }
      return false;
    }
    return false;
  }
  case AST_TUPLE:
  case AST_LIST:
  case AST_ARRAY: {
    size_t len = ast->data.AST_LIST.len;
    AudioStaticValue *items =
        len ? mir_arena_alloc(audio->arena, sizeof(AudioStaticValue) * len,
                              __alignof__(AudioStaticValue))
            : NULL;
    if (len && !items) {
      return false;
    }
    for (size_t i = 0; i < len; i++) {
      /* The audio HOF unrolling needs the collection's element count and each
         element's AST (so the callback can be inlined per element and the
         element re-lowered at runtime). It does NOT require the elements to be
         compile-time constants: e.g. an array of `(array_fill_const ... 0.,
         delay_line)` tuples has a static length/shape but runtime element
         values. So capture each element's AST, and only recurse for a real
         static kind if the element is itself statically evaluable; otherwise
         record it as a runtime element (NONE) carrying just the AST. */
      AudioStaticValue *item = items + i;
      Ast *element_ast = ast->data.AST_LIST.items + i;
      *item = (AudioStaticValue){
          .kind = AUDIO_STATIC_NONE,
          .ast = element_ast,
          .type = element_ast ? element_ast->type : NULL,
          .len = 0,
          .items = NULL,
      };
      audio_mir_static_eval(audio, element_ast, item);
    }
    out->kind = ast->tag == AST_TUPLE   ? AUDIO_STATIC_TUPLE
                : ast->tag == AST_ARRAY ? AUDIO_STATIC_ARRAY_LITERAL
                                        : AUDIO_STATIC_LIST;
    out->len = len;
    out->items = items;
    return true;
  }
  case AST_APPLICATION: {
    /* Direct `array_fill_const size value` with a static integer size is a
       fixed-size array whose elements are the runtime fill expression. Treat
       it like an array literal of `len` copies of the fill AST so HOFs can
       unroll over it. */
    Ast *fn = ast->data.AST_APPLICATION.function;
    if (!fn || fn->tag != AST_IDENTIFIER || !fn->data.AST_IDENTIFIER.value ||
        strcmp(fn->data.AST_IDENTIFIER.value, "array_fill_const") != 0 ||
        ast->data.AST_APPLICATION.len != 2) {
      return false;
    }
    int len = 0;
    if (!audio_mir_static_array_fill_len(ast->data.AST_APPLICATION.args,
                                         &len)) {
      return false;
    }
    Type *element_type = audio_mir_array_element_type(ast->type);
    if (!element_type) {
      return false;
    }
    Ast *fill = ast->data.AST_APPLICATION.args + 1;
    AudioStaticValue *items =
        len ? mir_arena_alloc(audio->arena, sizeof(AudioStaticValue) * len,
                              __alignof__(AudioStaticValue))
            : NULL;
    if (len && !items) {
      return false;
    }
    for (int i = 0; i < len; i++) {
      items[i] = (AudioStaticValue){
          .kind = AUDIO_STATIC_NONE,
          .ast = fill,
          .type = element_type,
          .len = 0,
          .items = NULL,
      };
      audio_mir_static_eval(audio, fill, items + i);
    }
    out->kind = AUDIO_STATIC_ARRAY_LITERAL;
    out->len = (size_t)len;
    out->items = items;
    return true;
  }
  case AST_EMPTY_CONTAINER:
    out->kind = AUDIO_STATIC_LIST;
    return true;
  default:
    return false;
  }
}

static bool audio_mir_static_int_count(AudioStaticValue *value,
                                       size_t *out_count) {
  if (out_count) {
    *out_count = 0;
  }
  if (!value || value->kind != AUDIO_STATIC_INT || !value->ast) {
    return false;
  }

  switch (value->ast->tag) {
  case AST_INT:
    if (value->ast->data.AST_INT.value < 0) {
      return false;
    }
    if (out_count) {
      *out_count = (size_t)value->ast->data.AST_INT.value;
    }
    return true;
  case AST_UINT64:
    if (value->ast->data.AST_UINT64.value > (uint64_t)INT_MAX) {
      return false;
    }
    if (out_count) {
      *out_count = (size_t)value->ast->data.AST_UINT64.value;
    }
    return true;
  default:
    return false;
  }
}

static AudioValue audio_mir_static_value_to_audio(AudioCompileCtx *audio,
                                                  AudioStaticValue *value);

static AudioValue audio_builtin_emit_feedback_net(const AudioBuiltin *builtin,
                                                  AudioCompileCtx *audio,
                                                  Ast *origin, AudioValue *args,
                                                  size_t argc) {
  (void)builtin;
  if (!audio || !origin || !args || argc != 5 ||
      origin->tag != AST_APPLICATION || origin->data.AST_APPLICATION.len != 5) {
    return AUDIO_VALUE_NULL;
  }

  double max_delay = 0.0;
  if (!audio_mir_value_const_double(audio, args[0].value, &max_delay) ||
      !isfinite(max_delay) || max_delay <= 0.0) {
    fprintf(stderr,
            "audio_jit: feedback_net max delay must be a constant > 0\n");
    return AUDIO_VALUE_NULL;
  }

  AudioStaticValue delays;
  AudioStaticValue matrix;
  Ast *ast_args = origin->data.AST_APPLICATION.args;
  if (!audio_mir_static_eval(audio, ast_args + 1, &delays) ||
      delays.kind != AUDIO_STATIC_ARRAY_LITERAL || delays.len == 0 ||
      !audio_mir_static_eval(audio, ast_args + 2, &matrix) ||
      matrix.kind != AUDIO_STATIC_ARRAY_LITERAL ||
      matrix.len != delays.len * delays.len) {
    fprintf(
        stderr,
        "audio_jit: feedback_net needs static delays and an N x N matrix\n");
    return AUDIO_VALUE_NULL;
  }

  AudioValue callback =
      audio_mir_callable_from_ast(audio, ast_args + 3, "feedback_net");
  if (!audio_mir_value_is_valid(callback)) {
    fprintf(stderr, "audio_jit: feedback_net callback is not audio-callable\n");
    return AUDIO_VALUE_NULL;
  }

  AudioValue input = args[4];
  int input_lanes = audio_mir_value_lane_count(input);
  int network_lanes = (int)delays.len;
  if (input_lanes != 1 && input_lanes != network_lanes) {
    fprintf(stderr,
            "audio_jit: feedback_net input lanes must be 1 or match delays\n");
    return AUDIO_VALUE_NULL;
  }

  size_t line_state_size = 0;
  int32_t max_samples = 0;
  if (!audio_mir_delay_state_size(audio, args[0], "feedback_net",
                                  &line_state_size, &max_samples)) {
    return AUDIO_VALUE_NULL;
  }

  Type *delay_type = args[1].type;
  MirBuilder *builder = audio->kernel_builder;
  AudioStateSlot *counter_slot = audio_mir_reserve_state_block(
      audio, sizeof(int32_t), __alignof__(int32_t), "feedback_net.counter");
  if (!counter_slot) {
    return AUDIO_VALUE_NULL;
  }
  MirValueId counter_ptr = audio_mir_state_slot_ptr(
      audio, builder, origin, audio->state_param, counter_slot->offset, &t_int);
  MirValueId write_index = mir_ptr_load(builder, &t_int, origin, counter_ptr);
  if (write_index == MIR_NO_VALUE) {
    return AUDIO_VALUE_NULL;
  }

  MirValueId *line_ptrs = audio_mir_alloc_lane_values(audio, network_lanes);
  MirValueId *delayed_values =
      audio_mir_alloc_lane_values(audio, network_lanes);
  if (!line_ptrs || !delayed_values) {
    return AUDIO_VALUE_NULL;
  }
  MirValueId output_sum = mir_const_double(builder, &t_num, origin, 0.0);
  MirValueId max_samples_value =
      mir_const_int(builder, &t_int, origin, max_samples);
  MirValueId write_phase =
      mir_primitive_cast(builder, &t_int, &t_num, origin, write_index);

  for (int lane = 0; lane < network_lanes; lane++) {
    AudioValue delay =
        audio_mir_static_value_to_audio(audio, delays.items + (size_t)lane);
    if (!audio_mir_value_is_valid(delay) ||
        audio_mir_value_lane_count(delay) != 1) {
      return AUDIO_VALUE_NULL;
    }

    AudioStateSlot *line_slot = audio_mir_reserve_state_block(
        audio, line_state_size, 8,
        mir_arena_printf(audio->arena, "feedback_net.line.%d", lane));
    if (!line_slot) {
      return AUDIO_VALUE_NULL;
    }
    MirValueId line_ptr =
        audio_mir_state_slot_ptr(audio, builder, origin, audio->state_param,
                                 line_slot->offset, audio->ptr_double_type);
    MirValueId line =
        audio_mir_array_view(audio, origin, delay_type, max_samples, line_ptr);
    AudioValue line_array = audio_mir_value(delay_type, line, 1);
    if (!audio_mir_value_is_valid(line_array)) {
      return AUDIO_VALUE_NULL;
    }
    line_ptrs[lane] = line_ptr;

    MirValueId delay_phase = mir_primitive_instr(
        builder, MIR_OP_FSUB, &t_num, origin,
        (MirValueId[]){write_phase,
                       mir_primitive_instr(
                           builder, MIR_OP_FDIV, &t_num, origin,
                           (MirValueId[]){delay.value, audio->spf_param}, 2)},
        2);
    AudioValue delayed = audio_mir_emit_tabread_values(
        audio, origin, line_array, audio_mir_value(&t_num, delay_phase, 1),
        "ylc_audio_tabread_samp_kernel");
    if (!audio_mir_value_is_valid(delayed)) {
      return AUDIO_VALUE_NULL;
    }

    delayed_values[lane] = delayed.value;
  }

  for (int lane = 0; lane < network_lanes; lane++) {
    AudioValue mixed_value = audio_mir_value(
        &t_num, mir_const_double(builder, &t_num, origin, 0.0), 1);
    MirValueId mixed = mixed_value.value;
    for (int column = 0; column < network_lanes; column++) {
      AudioValue coefficient = audio_mir_static_value_to_audio(
          audio, matrix.items + (size_t)lane * network_lanes + column);
      if (!audio_mir_value_is_valid(coefficient) ||
          audio_mir_value_lane_count(coefficient) != 1) {
        return AUDIO_VALUE_NULL;
      }
      MirValueId product = mir_primitive_instr(
          builder, MIR_OP_FMUL, &t_num, origin,
          (MirValueId[]){coefficient.value, delayed_values[column]}, 2);
      mixed = mir_primitive_instr(builder, MIR_OP_FADD, &t_num, origin,
                                  (MirValueId[]){mixed, product}, 2);
    }

    AudioValue processed = audio_mir_apply_audio_value(
        audio, origin, callback,
        (AudioValue[]){audio_mir_value(&t_num, mixed, 1)}, 1,
        mir_arena_printf(audio->arena, "feedback_net.callback.%d", lane));
    if (!audio_mir_value_is_valid(processed) ||
        audio_mir_value_lane_count(processed) != 1) {
      return AUDIO_VALUE_NULL;
    }

    MirValueId input_value =
        audio_mir_value_lane(input, input_lanes == 1 ? 0 : lane);
    MirValueId stored =
        mir_primitive_instr(builder, MIR_OP_FADD, &t_num, origin,
                            (MirValueId[]){input_value, processed.value}, 2);
    MirValueId element_ptr = mir_ptr_offset(
        builder, audio->ptr_double_type, origin, line_ptrs[lane], write_index);
    if (mir_ptr_store(builder, origin, element_ptr, stored) == MIR_NO_VALUE) {
      return AUDIO_VALUE_NULL;
    }

    output_sum = mir_primitive_instr(
        builder, MIR_OP_FADD, &t_num, origin,
        (MirValueId[]){output_sum, delayed_values[lane]}, 2);
  }

  MirValueId next_index = mir_iadd(builder, &t_int, origin, write_index,
                                   mir_const_int(builder, &t_int, origin, 1));
  next_index = mir_imod(builder, &t_int, origin, next_index, max_samples_value);
  mir_ptr_store(builder, origin, counter_ptr, next_index);

  MirValueId divisor =
      mir_const_double(builder, &t_num, origin, (double)network_lanes);
  MirValueId wet = mir_primitive_instr(builder, MIR_OP_FDIV, &t_num, origin,
                                       (MirValueId[]){output_sum, divisor}, 2);
  MirValueId input_value = audio_mir_value_lane(input, 0);
  MirValueId result = mir_primitive_instr(builder, MIR_OP_FADD, &t_num, origin,
                                          (MirValueId[]){input_value, wet}, 2);
  return audio_mir_value(&t_num, result, 1);
}

static AudioValue audio_builtin_emit_delay_proc(const AudioBuiltin *builtin,
                                                AudioCompileCtx *audio,
                                                Ast *origin, AudioValue *args,
                                                size_t argc) {
  (void)builtin;
  if (!audio || !origin || !args || argc != 3 ||
      origin->tag != AST_APPLICATION || origin->data.AST_APPLICATION.len != 3) {
    return AUDIO_VALUE_NULL;
  }

  AudioValue buffer = args[1];
  AudioValue input = args[2];
  if (!is_array_type(buffer.type) || audio_mir_value_lane_count(buffer) != 1 ||
      audio_mir_value_lane_count(input) != 1) {
    fprintf(
        stderr,
        "audio_jit: delay_proc expects one delay buffer and one input lane\n");
    return AUDIO_VALUE_NULL;
  }

  Ast *callback_ast = origin->data.AST_APPLICATION.args;
  if (!callback_ast || callback_ast->tag != AST_LAMBDA ||
      !callback_ast->data.AST_LAMBDA.body ||
      !callback_ast->data.AST_LAMBDA.params) {
    fprintf(stderr,
            "audio_jit: delay_proc callback must be a three-argument lambda\n");
    return AUDIO_VALUE_NULL;
  }

  AstList *params = callback_ast->data.AST_LAMBDA.params;
  if (!params || !params->next || !params->next->next ||
      params->next->next->next) {
    fprintf(stderr,
            "audio_jit: delay_proc callback needs (index, buffer, input)\n");
    return AUDIO_VALUE_NULL;
  }

  AudioMirArrayParts parts;
  if (!audio_mir_extract_array_parts(audio, origin, buffer, &parts)) {
    return AUDIO_VALUE_NULL;
  }

  AudioStateSlot *counter_slot = audio_mir_reserve_state_block(
      audio, sizeof(int32_t), __alignof__(int32_t), "delay_proc.counter");
  if (!counter_slot) {
    return AUDIO_VALUE_NULL;
  }
  MirBuilder *builder = audio->kernel_builder;
  MirValueId counter_ptr = audio_mir_state_slot_ptr(
      audio, builder, origin, audio->state_param, counter_slot->offset, &t_int);
  MirValueId write_index = mir_ptr_load(builder, &t_int, origin, counter_ptr);
  if (write_index == MIR_NO_VALUE) {
    return AUDIO_VALUE_NULL;
  }

  AudioLocalBinding *outer_locals = audio->locals;
  AudioValue index_value = audio_mir_value(&t_int, write_index, 1);
  if (!audio_mir_bind_local_value(audio, params->ast, index_value,
                                  callback_ast->data.AST_LAMBDA.body) ||
      !audio_mir_bind_local_value(audio, params->next->ast, buffer,
                                  callback_ast->data.AST_LAMBDA.body) ||
      !audio_mir_bind_local_value(audio, params->next->next->ast, input,
                                  callback_ast->data.AST_LAMBDA.body)) {
    audio->locals = outer_locals;
    return AUDIO_VALUE_NULL;
  }

  AudioValue output = audio_mir_expr(audio, callback_ast->data.AST_LAMBDA.body);
  audio->locals = outer_locals;
  if (!audio_mir_value_is_valid(output) ||
      audio_mir_value_lane_count(output) != 1) {
    fprintf(stderr, "audio_jit: delay_proc callback must return Double\n");
    return AUDIO_VALUE_NULL;
  }

  MirValueId element_ptr = mir_ptr_offset(builder, audio->ptr_double_type,
                                          origin, parts.data, write_index);
  if (mir_ptr_store(builder, origin, element_ptr, output.value) ==
      MIR_NO_VALUE) {
    return AUDIO_VALUE_NULL;
  }

  MirValueId next_index = mir_iadd(builder, &t_int, origin, write_index,
                                   mir_const_int(builder, &t_int, origin, 1));
  next_index = mir_imod(builder, &t_int, origin, next_index, parts.size);
  if (mir_ptr_store(builder, origin, counter_ptr, next_index) == MIR_NO_VALUE) {
    return AUDIO_VALUE_NULL;
  }

  return output;
}

static AudioValue audio_mir_static_index_value(AudioCompileCtx *audio,
                                               Ast *origin, size_t index) {
  if (!audio || !audio->kernel_builder || index > (size_t)INT_MAX) {
    return AUDIO_VALUE_NULL;
  }
  MirValueId value =
      mir_const_int(audio->kernel_builder, &t_int, origin, (int)index);
  return audio_mir_value(&t_int, value, 1);
}

static AudioValue audio_mir_make_builtin_callable(AudioCompileCtx *audio,
                                                  Ast *origin,
                                                  const char *name) {
  if (!audio || !name || audio_mir_builtin_arity(audio, name) <= 0) {
    return AUDIO_VALUE_NULL;
  }

  AudioPartialBuiltin *partial =
      mir_arena_alloc(audio->arena, sizeof(AudioPartialBuiltin),
                      __alignof__(AudioPartialBuiltin));
  if (!partial) {
    return AUDIO_VALUE_NULL;
  }
  *partial = (AudioPartialBuiltin){
      .name = name,
      .type = origin ? origin->type : NULL,
      .argc = 0,
      .args = NULL,
  };
  return (AudioValue){
      .kind = AUDIO_VALUE_PARTIAL_BUILTIN,
      .type = origin ? origin->type : NULL,
      .value = MIR_NO_VALUE,
      .lanes = 0,
      .vec = NULL,
      .synth = NULL,
      .partial_synth = NULL,
      .partial = partial,
  };
}

static AudioValue audio_mir_callable_from_ast(AudioCompileCtx *audio, Ast *ast,
                                              const char *prefix) {
  if (!audio || !ast) {
    return AUDIO_VALUE_NULL;
  }

  if (ast->tag == AST_LAMBDA) {
    static unsigned anon_local_counter = 0;
    const char *local_name =
        mir_arena_printf(audio->arena, "%s.callback.%u",
                         prefix ? prefix : "hof", anon_local_counter++);
    MirAudioSynthSymbol *synth =
        audio_mir_create_local_synth(audio, audio->mir_ctx, local_name, ast);
    return audio_mir_synth_value(ast->type, synth);
  }

  if (ast->tag == AST_IDENTIFIER || ast->tag == AST_RECORD_ACCESS) {
    MirAudioSynthSymbol *synth = audio_mir_ast_audio_symbol(audio, ast);
    if (synth) {
      return audio_mir_synth_value(ast->type, synth);
    }

    const char *name = audio_mir_callable_name(ast);
    AudioValue builtin = audio_mir_make_builtin_callable(audio, ast, name);
    if (audio_mir_value_is_valid(builtin)) {
      return builtin;
    }

    return audio_mir_mir_expr(audio, ast);
  }

  if (ast->tag == AST_APPLICATION) {
    Ast *flat = audio_mir_application_flatten_any(audio, ast);
    MirAudioSynthSymbol *synth =
        audio_mir_application_audio_symbol(audio, flat);
    if (synth) {
      if (audio_mir_application_is_partial(flat)) {
        return audio_mir_make_partial_synth(audio, flat, synth);
      }
      fprintf(stderr, "audio_jit: HOF callback `%s` is already fully applied\n",
              synth->name ? synth->name : "<audio synth>");
      return AUDIO_VALUE_NULL;
    }

    const char *name = audio_mir_application_name(ast);
    if (name && audio_mir_application_is_partial(ast) &&
        audio_mir_builtin_arity(audio, name) > 0) {
      return audio_mir_make_partial_builtin(audio, ast, name);
    }

    AudioValue value = audio_mir_expr(audio, ast);
    if (value.kind == AUDIO_VALUE_PARTIAL_BUILTIN ||
        value.kind == AUDIO_VALUE_PARTIAL_SYNTH ||
        value.kind == AUDIO_VALUE_MIR) {
      return value;
    }
  }

  return AUDIO_VALUE_NULL;
}

static AudioValue audio_mir_static_value_to_audio(AudioCompileCtx *audio,
                                                  AudioStaticValue *value) {
  if (!value || !value->ast) {
    return AUDIO_VALUE_NULL;
  }
  return audio_mir_expr(audio, value->ast);
}

typedef enum AudioHofMode {
  AUDIO_HOF_NONE,
  AUDIO_HOF_MAP,
  AUDIO_HOF_FOLD,
  AUDIO_HOF_FOLDI,
  AUDIO_HOF_MAPI,
} AudioHofMode;

typedef enum AudioHofDomain {
  AUDIO_HOF_DOMAIN_ANY,
  AUDIO_HOF_DOMAIN_COLLECTION,
  AUDIO_HOF_DOMAIN_LIST,
  AUDIO_HOF_DOMAIN_ARRAY,
  AUDIO_HOF_DOMAIN_INT,
} AudioHofDomain;

typedef struct AudioHofSpec {
  AudioHofMode mode;
  AudioHofDomain domain;
  const char *name;
} AudioHofSpec;

static AudioHofSpec audio_mir_hof_spec(const char *name) {
  AudioHofSpec none = {
      .mode = AUDIO_HOF_NONE,
      .domain = AUDIO_HOF_DOMAIN_ANY,
      .name = name,
  };
  if (!name) {
    return none;
  }

  if (strcmp(name, "map") == 0) {
    return (AudioHofSpec){AUDIO_HOF_MAP, AUDIO_HOF_DOMAIN_COLLECTION, name};
  }
  if (strcmp(name, "fold") == 0) {
    return (AudioHofSpec){AUDIO_HOF_FOLD, AUDIO_HOF_DOMAIN_ANY, name};
  }
  if (strcmp(name, "foldi") == 0) {
    return (AudioHofSpec){AUDIO_HOF_FOLDI, AUDIO_HOF_DOMAIN_ANY, name};
  }

  if (strcmp(name, "int_fold") == 0 || strcmp(name, "int_foldi") == 0) {
    return (AudioHofSpec){AUDIO_HOF_FOLDI, AUDIO_HOF_DOMAIN_INT, name};
  }

  if (strcmp(name, "list_map") == 0) {
    return (AudioHofSpec){AUDIO_HOF_MAP, AUDIO_HOF_DOMAIN_LIST, name};
  }
  if (strcmp(name, "list_fold") == 0) {
    return (AudioHofSpec){AUDIO_HOF_FOLD, AUDIO_HOF_DOMAIN_LIST, name};
  }
  if (strcmp(name, "list_foldi") == 0) {
    return (AudioHofSpec){AUDIO_HOF_FOLDI, AUDIO_HOF_DOMAIN_LIST, name};
  }

  if (strcmp(name, "array_map") == 0) {
    return (AudioHofSpec){AUDIO_HOF_MAP, AUDIO_HOF_DOMAIN_ARRAY, name};
  }
  if (strcmp(name, "array_fold") == 0) {
    return (AudioHofSpec){AUDIO_HOF_FOLD, AUDIO_HOF_DOMAIN_ARRAY, name};
  }
  if (strcmp(name, "array_foldi") == 0) {
    return (AudioHofSpec){AUDIO_HOF_FOLDI, AUDIO_HOF_DOMAIN_ARRAY, name};
  }
  if (strcmp(name, "array_mapi") == 0 || strcmp(name, "mapi") == 0) {
    return (AudioHofSpec){AUDIO_HOF_MAPI, AUDIO_HOF_DOMAIN_ARRAY, name};
  }

  return none;
}

static bool audio_mir_hof_domain_matches(AudioHofSpec spec,
                                         AudioStaticValueKind kind) {
  switch (spec.domain) {
  case AUDIO_HOF_DOMAIN_ANY:
    return kind == AUDIO_STATIC_LIST || kind == AUDIO_STATIC_ARRAY_LITERAL ||
           kind == AUDIO_STATIC_INT;
  case AUDIO_HOF_DOMAIN_COLLECTION:
    return kind == AUDIO_STATIC_LIST || kind == AUDIO_STATIC_ARRAY_LITERAL;
  case AUDIO_HOF_DOMAIN_LIST:
    return kind == AUDIO_STATIC_LIST;
  case AUDIO_HOF_DOMAIN_ARRAY:
    return kind == AUDIO_STATIC_ARRAY_LITERAL;
  case AUDIO_HOF_DOMAIN_INT:
    return kind == AUDIO_STATIC_INT;
  }
  return false;
}

static AudioValue audio_mir_emit_map_result(AudioCompileCtx *audio, Ast *app,
                                            AudioStaticValue *collection,
                                            MirValueIdVec items) {
  if (!audio || !app || !collection) {
    return AUDIO_VALUE_NULL;
  }

  MirValueId result = MIR_NO_VALUE;
  if (collection->kind == AUDIO_STATIC_ARRAY_LITERAL) {
    result = mir_array_literal(audio->kernel_builder, app->type, app, items);
  } else {
    result = mir_list_empty(audio->kernel_builder, app->type, app);
    for (size_t i = items.len; i > 0; i--) {
      result = mir_list_cons(audio->kernel_builder, app->type, app,
                             items.items[i - 1], result);
      if (result == MIR_NO_VALUE) {
        return AUDIO_VALUE_NULL;
      }
    }
  }

  return audio_mir_wrap_mir_value(audio, app, app->type, result);
}

static AudioValue audio_mir_emit_audio_hof(AudioCompileCtx *audio, Ast *app,
                                           const char *name) {
  if (!audio || !app || !name || app->tag != AST_APPLICATION) {
    return AUDIO_VALUE_NULL;
  }

  AudioHofSpec spec = audio_mir_hof_spec(name);
  bool is_map = spec.mode == AUDIO_HOF_MAP;
  bool is_mapi = spec.mode == AUDIO_HOF_MAPI;
  bool is_foldi = spec.mode == AUDIO_HOF_FOLDI;
  if (spec.mode == AUDIO_HOF_NONE) {
    return AUDIO_VALUE_NULL;
  }

  size_t expected_argc = (is_map || is_mapi) ? 2 : 3;
  if (app->data.AST_APPLICATION.len != expected_argc) {
    return AUDIO_VALUE_NULL;
  }

  Ast *callback_ast = app->data.AST_APPLICATION.args;
  Ast *collection_ast = app->data.AST_APPLICATION.args + 1;
  AudioStaticValue collection;

  if (!audio_mir_static_eval(audio, collection_ast, &collection)) {
    fprintf(stderr, "audio_jit: %s domain must be static\n", name);
    return AUDIO_VALUE_NULL;
  }

  bool integer_domain = collection.kind == AUDIO_STATIC_INT;
  if (!audio_mir_hof_domain_matches(spec, collection.kind)) {
    fprintf(stderr, "audio_jit: %s domain has the wrong static shape\n", name);
    return AUDIO_VALUE_NULL;
  }

  size_t integer_count = 0;
  if (integer_domain &&
      !audio_mir_static_int_count(&collection, &integer_count)) {
    fprintf(stderr,
            "audio_jit: %s integer domain must be non-negative and <= %d\n",
            name, INT_MAX);
    return AUDIO_VALUE_NULL;
  }

  AudioValue callback = audio_mir_callable_from_ast(audio, callback_ast, name);
  if (!audio_mir_value_is_valid(callback)) {
    fprintf(stderr, "audio_jit: %s callback is not audio-callable\n", name);
    return AUDIO_VALUE_NULL;
  }

  static unsigned hof_callsite_counter = 0;
  unsigned callsite = hof_callsite_counter++;

  if (is_map) {
    MirValueIdVec results = {0};
    for (size_t i = 0; i < collection.len; i++) {
      AudioValue element =
          audio_mir_static_value_to_audio(audio, collection.items + i);

      if (!audio_mir_value_is_valid(element) ||
          audio_mir_value_lane_count(element) <= 0) {
        return AUDIO_VALUE_NULL;
      }

      const char *prefix =
          mir_arena_printf(audio->arena, "map.%u.%zu", callsite, i);

      AudioValue mapped = audio_mir_apply_audio_value(
          audio, collection.items[i].ast, callback, &element, 1, prefix);

      if (!audio_mir_value_is_valid(mapped) || mapped.value == MIR_NO_VALUE) {
        return AUDIO_VALUE_NULL;
      }

      mir_value_id_vec_push(audio->arena, &results, mapped.value);
    }
    return audio_mir_emit_map_result(audio, app, &collection, results);
  }

  if (is_mapi) {
    /* array_mapi: map with index. Builds a result array like map, but the
       callback receives (index, element) per iteration (index first, matching
       foldi's index-then-value convention). */
    MirValueIdVec results = {0};
    for (size_t i = 0; i < collection.len; i++) {
      AudioValue element =
          audio_mir_static_value_to_audio(audio, collection.items + i);

      if (!audio_mir_value_is_valid(element) ||
          audio_mir_value_lane_count(element) <= 0) {
        return AUDIO_VALUE_NULL;
      }

      AudioValue index =
          audio_mir_static_index_value(audio, collection.items[i].ast, i);
      if (!audio_mir_value_is_valid(index)) {
        return AUDIO_VALUE_NULL;
      }

      AudioValue cb_args[] = {index, element};
      const char *prefix =
          mir_arena_printf(audio->arena, "mapi.%u.%zu", callsite, i);

      AudioValue mapped = audio_mir_apply_audio_value(
          audio, collection.items[i].ast, callback, cb_args, 2, prefix);

      if (!audio_mir_value_is_valid(mapped) || mapped.value == MIR_NO_VALUE) {
        return AUDIO_VALUE_NULL;
      }

      mir_value_id_vec_push(audio->arena, &results, mapped.value);
    }
    return audio_mir_emit_map_result(audio, app, &collection, results);
  }

  AudioValue acc = audio_mir_expr(audio, app->data.AST_APPLICATION.args + 2);
  if (!audio_mir_value_is_valid(acc) || audio_mir_value_lane_count(acc) <= 0) {
    return AUDIO_VALUE_NULL;
  }

  size_t iteration_count = integer_domain ? integer_count : collection.len;
  for (size_t i = 0; i < iteration_count; i++) {
    Ast *iteration_origin =
        integer_domain ? collection_ast : collection.items[i].ast;
    const char *prefix =
        mir_arena_printf(audio->arena, "%s.%u.%zu", name, callsite, i);
    if (is_foldi) {
      AudioValue index =
          audio_mir_static_index_value(audio, iteration_origin, i);
      if (!audio_mir_value_is_valid(index)) {
        return AUDIO_VALUE_NULL;
      }
      if (integer_domain) {
        AudioValue cb_args[] = {index, acc};
        acc = audio_mir_apply_audio_value(audio, iteration_origin, callback,
                                          cb_args, 2, prefix);
      } else {
        AudioValue element =
            audio_mir_static_value_to_audio(audio, collection.items + i);
        if (!audio_mir_value_is_valid(element) ||
            audio_mir_value_lane_count(element) <= 0) {
          return AUDIO_VALUE_NULL;
        }
        AudioValue cb_args[] = {index, acc, element};
        acc = audio_mir_apply_audio_value(audio, iteration_origin, callback,
                                          cb_args, 3, prefix);
      }
    } else {
      AudioValue element =
          integer_domain
              ? audio_mir_static_index_value(audio, iteration_origin, i)
              : audio_mir_static_value_to_audio(audio, collection.items + i);
      if (!audio_mir_value_is_valid(element) ||
          audio_mir_value_lane_count(element) <= 0) {
        return AUDIO_VALUE_NULL;
      }
      AudioValue cb_args[] = {acc, element};
      acc = audio_mir_apply_audio_value(audio, iteration_origin, callback,
                                        cb_args, 2, prefix);
    }

    if (!audio_mir_value_is_valid(acc) ||
        audio_mir_value_lane_count(acc) <= 0) {
      return AUDIO_VALUE_NULL;
    }
  }

  return acc;
}

static AudioValue audio_mir_let(AudioCompileCtx *audio, Ast *ast) {
  if (ast->tag != AST_LET || !ast->data.AST_LET.expr) {
    return AUDIO_VALUE_NULL;
  }

  Ast *binding = ast->data.AST_LET.binding;
  Ast *expr = ast->data.AST_LET.expr;
  Ast *in_expr = ast->data.AST_LET.in_expr;

  /* A decorated local lambda must use synth capture lowering, not closures. */
  Ast *lambda = expr;
  const char *decorator = audio_mir_application_name(expr);
  if (decorator && strcmp(decorator, "Audio") == 0 &&
      expr->data.AST_APPLICATION.len == 1) {
    lambda = expr->data.AST_APPLICATION.args;
  }

  if (binding && binding->tag != AST_IDENTIFIER &&
      binding->tag != AST_PLACEHOLDER_ID) {
    return audio_mir_mir_expr(audio, ast);
  }

  if (in_expr && audio->mir_ctx) {
    MirCtx *outer_ctx = audio->mir_ctx;
    AudioLocalBinding *outer_locals = audio->locals;
    MIR_STACK_ALLOC_CTX_PUSH(cont_ctx, audio->kernel_builder, outer_ctx)
    audio->mir_ctx = &cont_ctx;
    if (lambda->tag == AST_LAMBDA) {
      if (!audio_mir_bind_local_synth(audio, &cont_ctx, binding, lambda)) {
        audio->mir_ctx = outer_ctx;
        audio->locals = outer_locals;
        return AUDIO_VALUE_NULL;
      }
      AudioValue result = audio_mir_expr(audio, in_expr);
      audio->mir_ctx = outer_ctx;
      audio->locals = outer_locals;
      return result;
    }
    AudioValue value = audio_mir_expr(audio, expr);
    if (!audio_mir_bind_local_value(audio, binding, value, expr)) {
      audio->mir_ctx = outer_ctx;
      audio->locals = outer_locals;
      return AUDIO_VALUE_NULL;
    }
    AudioValue result = audio_mir_expr(audio, in_expr);
    audio->mir_ctx = outer_ctx;
    audio->locals = outer_locals;
    return result;
  }

  if (lambda->tag == AST_LAMBDA) {
    if (!audio_mir_bind_local_synth(audio, audio->mir_ctx, binding, lambda)) {
      return AUDIO_VALUE_NULL;
    }
    MirValueId unit = mir_const_void(audio->kernel_builder, &t_void, ast);
    return audio_mir_value(&t_void, unit, 1);
  }

  AudioValue value = audio_mir_expr(audio, expr);
  if (!audio_mir_bind_local_value(audio, binding, value, expr)) {
    return AUDIO_VALUE_NULL;
  }
  return value;
}

static AudioValue audio_mir_match_expr(AudioCompileCtx *audio, Ast *ast) {
  if (!audio || !ast || ast->tag != AST_MATCH || !ast->data.AST_MATCH.expr) {
    return AUDIO_VALUE_NULL;
  }

  AudioValue scrutinee = audio_mir_expr(audio, ast->data.AST_MATCH.expr);
  if (!audio_mir_value_is_valid(scrutinee) ||
      audio_mir_value_lane_count(scrutinee) != 1) {
    fprintf(stderr, "audio_jit: match requires a scalar scrutinee\n");
    return AUDIO_VALUE_NULL;
  }

  AudioValue result = AUDIO_VALUE_NULL;
  MirBuilder *builder = audio->kernel_builder;
  MirValueId scrutinee_value = audio_mir_value_lane(scrutinee, 0);
  Type *scrutinee_type = audio_mir_value_lane_type(scrutinee, 0);
  int lanes = 1;

  for (int i = ast->data.AST_MATCH.len - 1; i >= 0; i--) {
    Ast *pattern = ast->data.AST_MATCH.branches + (i * 2);
    Ast *body = pattern + 1;
    AudioValue branch = audio_mir_expr(audio, body);
    int branch_lanes = audio_mir_value_lane_count(branch);
    if (!audio_mir_value_is_valid(branch) || branch_lanes <= 0) {
      fprintf(stderr, "audio_jit: invalid audio match branch\n");
      return AUDIO_VALUE_NULL;
    }
    if (branch_lanes > lanes) {
      lanes = branch_lanes;
    }

    bool wildcard =
        pattern->tag == AST_PLACEHOLDER_ID ||
        (pattern->tag == AST_IDENTIFIER && pattern->data.AST_IDENTIFIER.value &&
         strcmp(pattern->data.AST_IDENTIFIER.value, "_") == 0);
    if (wildcard) {
      result = branch;
      continue;
    }

    AudioValue pattern_value = audio_mir_expr(audio, pattern);
    if (!audio_mir_value_is_valid(pattern_value) ||
        audio_mir_value_lane_count(pattern_value) != 1) {
      return AUDIO_VALUE_NULL;
    }

    MirValueId pattern_scalar = audio_mir_cast_if_needed(
        builder, pattern, pattern_value.value,
        audio_mir_value_lane_type(pattern_value, 0), scrutinee_type);
    MirValueId condition;
    if (scrutinee_type->kind == T_BOOL) {
      condition = mir_beq(builder, pattern, scrutinee_value, pattern_scalar);
    } else if (scrutinee_type->kind == T_INT) {
      condition = mir_ieq(builder, pattern, scrutinee_value, pattern_scalar);
    } else if (scrutinee_type->kind == T_NUM) {
      condition = mir_feq(builder, pattern, scrutinee_value, pattern_scalar);
    } else {
      fprintf(stderr, "audio_jit: unsupported audio match scrutinee\n");
      return AUDIO_VALUE_NULL;
    }

    if (!audio_mir_value_is_valid(result)) {
      result = branch;
      continue;
    }
    if (audio_mir_value_lane_type(result, 0)->kind != T_NUM ||
        audio_mir_value_lane_type(branch, 0)->kind != T_NUM) {
      fprintf(stderr, "audio_jit: match branches must return Double\n");
      return AUDIO_VALUE_NULL;
    }

    MirValueId condition_num =
        mir_primitive_cast(builder, &t_bool, &t_num, pattern, condition);
    MirValueId inverse = mir_fsub(
        builder, &t_num, pattern,
        mir_const_double(builder, &t_num, pattern, 1.0), condition_num);
    MirValueId *selected = audio_mir_alloc_lane_values(audio, lanes);
    if (!selected) {
      return AUDIO_VALUE_NULL;
    }
    for (int lane = 0; lane < lanes; lane++) {
      MirValueId selected_true = mir_fmul(builder, &t_num, body, condition_num,
                                          audio_mir_value_lane(branch, lane));
      MirValueId selected_false = mir_fmul(builder, &t_num, body, inverse,
                                           audio_mir_value_lane(result, lane));
      selected[lane] =
          mir_fadd(builder, &t_num, body, selected_true, selected_false);
    }
    result = lanes == 1 ? audio_mir_value(&t_num, selected[0], 1)
                        : audio_mir_multi_value(audio, ast, ast->type, selected,
                                                lanes);
  }

  return result;
}

static AudioValue audio_mir_expr(AudioCompileCtx *audio, Ast *ast) {
  if (!audio || !ast) {
    return AUDIO_VALUE_NULL;
  }

  switch (ast->tag) {
  case AST_BODY: {
    AudioValue value = AUDIO_VALUE_NULL;
    for (AstList *l = ast->data.AST_BODY.stmts; l; l = l->next) {
      value = audio_mir_expr(audio, l->ast);
    }
    return value;
  }
  case AST_LET:
    return audio_mir_let(audio, ast);
  case AST_MATCH:
    return audio_mir_match_expr(audio, ast);
  case AST_ARRAY:
    return audio_mir_array_literal(audio, ast);
  case AST_TUPLE: {
    /* Lower each field through audio_mir_expr so audio builtins inside a
       tuple (e.g. `array_fill_const` as a field of the `dls` element) dispatch
       to their state-slot-backed lowering instead of falling through to the
       general MIR path (which would heap-allocate them per kernel call). */
    size_t len = ast->data.AST_LIST.len;
    if (!ast->type || ast->type->kind != T_CONS) {
      return audio_mir_mir_expr(audio, ast);
    }
    MirValueIdVec items = {0};
    for (size_t i = 0; i < len; i++) {
      AudioValue field = audio_mir_expr(audio, ast->data.AST_LIST.items + i);
      if (!audio_mir_value_is_valid(field) || field.value == MIR_NO_VALUE) {
        return AUDIO_VALUE_NULL;
      }
      mir_value_id_vec_push(audio->arena, &items, field.value);
    }
    MirValueId tuple = mir_tuple(audio->kernel_builder, ast->type, ast, items);
    return audio_mir_wrap_mir_value(audio, ast, ast->type, tuple);
  }
  case AST_IDENTIFIER: {
    AudioValue *local =
        audio_mir_lookup_local(audio, ast->data.AST_IDENTIFIER.value);
    if (local) {
      return *local;
    }
    MirAudioSynthSymbol *synth = audio_mir_ast_audio_symbol(audio, ast);
    return synth ? audio_mir_synth_value(ast->type, synth)
                 : audio_mir_mir_expr(audio, ast);
  }
  case AST_APPLICATION: {
    Ast *root = audio_mir_application_root_function(ast);
    const char *root_name = root && root->tag == AST_IDENTIFIER
                                ? root->data.AST_IDENTIFIER.value
                                : NULL;
    if (root_name && (strcmp(root_name, "delay_proc") == 0 ||
                      strcmp(root_name, "feedback_net") == 0)) {
      ast = audio_mir_application_flatten_any(audio, ast);
    }
    ast = audio_mir_application_flatten_if_saturated(audio, ast);
    const char *name = audio_mir_application_name(ast);
    const char *callable_name = audio_mir_application_callable_name(ast);
    const char *builtin_name = name ? name : callable_name;

    /* Math.rrand inside @Audio still lowers to the stateful rrand kernel,
       but the scalar spelling is deprecated in audio callback code. */
    if (builtin_name && strcmp(builtin_name, "rrand") == 0 &&
        !name && ast->data.AST_APPLICATION.function &&
        ast->data.AST_APPLICATION.function->tag == AST_RECORD_ACCESS) {
      fprintf(stderr,
              "audio_jit: Math.rrand inside @Audio is deprecated; "
              "use the rrand ugen\n");
    }

    if (audio_mir_hof_spec(callable_name).mode != AUDIO_HOF_NONE) {
      AudioValue hof = audio_mir_emit_audio_hof(audio, ast, callable_name);
      if (audio_mir_value_is_valid(hof)) {
        return hof;
      }
      return AUDIO_VALUE_NULL;
    }

    if (builtin_name && audio_mir_application_is_partial(ast) &&
        audio_mir_builtin_arity(audio, builtin_name) > 0) {
      return audio_mir_make_partial_builtin(audio, ast, builtin_name);
    }

    AudioValue *local = name ? audio_mir_lookup_local(audio, name) : NULL;
    if (local && local->kind == AUDIO_VALUE_PARTIAL_BUILTIN) {
      return audio_mir_apply_partial_builtin(audio, ast, local->partial);
    }
    if (local && local->kind == AUDIO_VALUE_PARTIAL_SYNTH) {
      size_t argc;
      AudioValue *args = audio_mir_lower_app_args(audio, ast, &argc);
      if (argc && !args) {
        return AUDIO_VALUE_NULL;
      }
      return audio_mir_apply_audio_value(audio, ast, *local, args, argc, NULL);
    }

    MirAudioSynthSymbol *synth = audio_mir_application_audio_symbol(audio, ast);
    if (synth) {
      if (audio_mir_application_is_partial(ast)) {
        return audio_mir_make_partial_synth(audio, ast, synth);
      }
      return audio_mir_emit_synth_in_audio_context(audio, ast, synth);
    }

    if (audio_mir_application_is_partial(ast)) {
      return audio_mir_mir_expr(audio, ast);
    }

    if (!name && ast->data.AST_APPLICATION.function &&
        ast->data.AST_APPLICATION.function->tag == AST_APPLICATION) {
      AudioValue callee =
          audio_mir_expr(audio, ast->data.AST_APPLICATION.function);
      if (callee.kind == AUDIO_VALUE_PARTIAL_BUILTIN) {
        return audio_mir_apply_partial_builtin(audio, ast, callee.partial);
      }
      if (callee.kind == AUDIO_VALUE_PARTIAL_SYNTH) {
        size_t argc;
        AudioValue *args = audio_mir_lower_app_args(audio, ast, &argc);
        if (argc && !args) {
          return AUDIO_VALUE_NULL;
        }
        return audio_mir_apply_audio_value(audio, ast, callee, args, argc,
                                           NULL);
      }
    }

    if (name) {
      if (strcmp(name, "Double") == 0 &&
          audio_mir_application_value_arg_count(ast) == 1) {
        AudioValue input =
            audio_mir_expr(audio, ast->data.AST_APPLICATION.args);
        int lanes = audio_mir_value_lane_count(input);
        if (!audio_mir_value_is_valid(input) || lanes <= 0) {
          return AUDIO_VALUE_NULL;
        }

        MirValueId *values =
            lanes > 1 ? audio_mir_alloc_lane_values(audio, lanes) : NULL;
        if (lanes > 1 && !values) {
          return AUDIO_VALUE_NULL;
        }

        for (int lane = 0; lane < lanes; lane++) {
          MirValueId value = audio_mir_num_lane(audio, ast, input, lane);
          if (value == MIR_NO_VALUE) {
            return AUDIO_VALUE_NULL;
          }
          if (lanes == 1) {
            return audio_mir_value(&t_num, value, 1);
          }
          values[lane] = value;
        }

        return audio_mir_multi_value_typed(audio, ast, ast->type, &t_num,
                                           values, lanes);
      }

      static const struct {
        const char *name;
        AudioValue (*fn)(AudioCompileCtx *, Ast *);
      } operators[] = {
          {"+", sum_signals}, {"-", sub_signals},
          {"*", mul_signals}, {"/", div_signals},
          {"%", mod_signals}, {">=", gte_signals},
          {">", gt_signals},  {"<=", lte_signals},
          {"<", lt_signals},  {"~", multichannel_operator},
      };
      for (size_t i = 0; i < sizeof(operators) / sizeof(operators[0]); i++) {
        if (strcmp(name, operators[i].name) == 0) {
          return operators[i].fn(audio, ast);
        }
      }

      if (strcmp(name, "array_fill_const") == 0) {
        return audio_mir_array_fill_const(audio, ast);
      }
      if (strcmp(name, "array_fill") == 0) {
        return audio_mir_array_fill(audio, ast);
      }
      if (strcmp(name, "delay_line") == 0) {
        return audio_mir_delay_line(audio, ast);
      }
      if (strcmp(name, "array_size") == 0) {
        return audio_mir_array_size_value(audio, ast);
      }
      if (strcmp(name, "array_at") == 0) {
        return audio_mir_array_at_value(audio, ast);
      }
      if (strcmp(name, "array_set") == 0) {
        return audio_mir_array_set_value(audio, ast);
      }

      if (audio_mir_builtin_arity(audio, builtin_name) > 0) {
        size_t argc;
        AudioValue *args;
        if (strcmp(builtin_name, "feedback_net") == 0 ||
            strcmp(builtin_name, "delay_proc") == 0) {
          argc = audio_mir_application_value_arg_count(ast);
          args = argc ? mir_arena_alloc(audio->arena, sizeof(AudioValue) * argc,
                                        __alignof__(AudioValue))
                      : NULL;
          if (argc && !args) {
            return AUDIO_VALUE_NULL;
          }
          size_t callback_index =
              strcmp(builtin_name, "delay_proc") == 0 ? 0 : 3;
          for (size_t i = 0; i < argc; i++) {
            if (i == callback_index) {
              args[i] = AUDIO_VALUE_NULL;
              continue;
            }
            args[i] = audio_mir_expr(audio, ast->data.AST_APPLICATION.args + i);
            if (!audio_mir_value_is_valid(args[i])) {
              return AUDIO_VALUE_NULL;
            }
          }
        } else {
          args = audio_mir_lower_app_args(audio, ast, &argc);
        }
        if (argc && !args) {
          return AUDIO_VALUE_NULL;
        }
        return audio_mir_emit_builtin_values(audio, ast, builtin_name, args,
                                             argc);
      }
    } else if (audio_mir_builtin_arity(audio, builtin_name) > 0) {
      size_t argc;
      AudioValue *args = audio_mir_lower_app_args(audio, ast, &argc);
      if (argc && !args) {
        return AUDIO_VALUE_NULL;
      }
      return audio_mir_emit_builtin_values(audio, ast, builtin_name, args,
                                           argc);
    }

    return audio_mir_call_application(audio, ast);
  }
  default:
    return audio_mir_mir_expr(audio, ast);
  }
}

static bool audio_mir_bind_kernel_abi(AudioCompileCtx *audio, MirCtx *mir_ctx) {
  if (!audio || !audio->kernel_fn || !mir_ctx ||
      audio->kernel_fn->params.len < 4) {
    return false;
  }

  for (size_t i = 0; i < audio->kernel_fn->params.len; i++) {
    MirParam *param = &audio->kernel_fn->params.items[i];
    if (!audio_mir_bind_value_name(mir_ctx, param->name, param->value)) {
      return false;
    }
  }

  audio->node_param = audio->kernel_fn->params.items[0].value;
  audio->state_param = audio->kernel_fn->params.items[1].value;
  audio->frame_param = audio->kernel_fn->params.items[2].value;
  audio->spf_param = audio->kernel_fn->params.items[3].value;
  return true;
}

static void audio_mir_emit_kernel(AudioCompileCtx *audio) {
  if (!audio || !audio->bundle || !audio->kernel_fn || !audio->lambda ||
      audio->lambda->tag != AST_LAMBDA) {
    return;
  }

  MirCtx kernel_ctx = {
      .env = audio->parent_ctx && audio->parent_ctx->env
                 ? audio->parent_ctx->env
                 : audio->program->type_env,
      .frame = NULL,
      .current_module = audio->parent_ctx ? audio->parent_ctx->current_module
                                          : audio->program->root_module,
      .export_bindings = false,
      .prefer_global_loads = true,
      .extension_kind = MIR_AUDIO_CONTEXT_KIND,
      .extension_data = audio,
  };
  ht frame_table;
  MirStackFrame frame;
  /* Do NOT chain the kernel frame to the parent context's frame: the parent
     frame holds MIR_SYMBOL_VALUE entries (e.g. `_min`, `Filter`) bound in the
     enclosing module/top-level function with program-relative value IDs that
     are meaningless in this kernel function. mir_ctx_lookup_value would walk
     the chain, find a stale value ID, and mis-resolve the identifier to an
     unrelated local (e.g. the `node` param at id 0) — which then gets *called*
     as a function, segfaulting at runtime. The kernel resolves enclosing
     symbols by name via mir_resolve_ast_symbol / mir_program_find_* instead. */
  mir_stack_frame_init(audio->kernel_fn->arena, &frame_table, &frame, NULL);
  kernel_ctx.frame = &frame;
  audio->mir_ctx = &kernel_ctx;

  MirValueId kernel_value = MIR_NO_VALUE;
  if (audio_mir_bind_kernel_abi(audio, &kernel_ctx) &&
      audio_mir_bind_kernel_lambda_params(audio, &kernel_ctx)) {
    AudioValue value =
        audio_mir_expr(audio, audio->lambda->data.AST_LAMBDA.body);
    kernel_value = value.value;
    audio->bundle->output_lanes = audio_mir_value_lane_count(value);
    if (value.type) {
      audio_mir_set_fn_return_type(audio->arena, audio->kernel_fn, value.type);
    }
  }

  if (kernel_value == MIR_NO_VALUE) {
    kernel_value = mir_const_undef(audio->kernel_builder,
                                   audio_mir_kernel_return_type(audio->bundle),
                                   audio->app);
  }
  mir_builder_set_return(audio->kernel_builder, kernel_value);
  audio->mir_ctx = NULL;
}

static void audio_mir_emit_init(AudioCompileCtx *audio) {
  if (!audio || !audio->init_fn || audio->init_fn->params.len < 1) {
    return;
  }

  MirValueId state = audio->init_fn->params.items[0].value;
  for (AudioStateSlot *slot = audio->state_slots; slot; slot = slot->next) {
    if (is_buffer_ref(slot->type)) {
      continue;
    }
    if (slot->zero_bytes) {
      MirValueId ptr = audio_mir_state_slot_ptr(
          audio, audio->init_builder, audio->app, state, slot->offset, &t_char);
      audio_mir_emit_memzero(audio, audio->app, ptr, slot->size);
      continue;
    }

    MirValueId ptr =
        audio_mir_state_slot_ptr(audio, audio->init_builder, audio->app, state,
                                 slot->offset, slot->type);
    MirValueId zero =
        audio_mir_zero_value(audio->init_builder, slot->type, audio->app);
    if (ptr != MIR_NO_VALUE && zero != MIR_NO_VALUE) {
      mir_ptr_store(audio->init_builder, audio->app, ptr, zero);
    }
  }

  audio_mir_emit_state_init_stores(audio, state);
  audio_mir_emit_init_calls(audio, audio->init_calls, state);

  MirValueId init_ret =
      mir_const_void(audio->init_builder, &t_void, audio->app);
  mir_builder_set_return(audio->init_builder, init_ret);
}

static MirValueId audio_mir_read_frame_input_lane(AudioCompileCtx *audio,
                                                  size_t input_index,
                                                  int lane) {
  MirBuilder *b = audio->frame_builder;
  MirValueId index = mir_const_int(b, &t_int, audio->app, (int)input_index);
  MirValueId slot = mir_ptr_offset(b, audio->ptr_ptr_type, audio->app,
                                   audio->inputs_param, index);
  MirValueId inlet = mir_ptr_load(b, &t_ptr, audio->app, slot);

  Type *read_params[] = {&t_ptr, &t_int, &t_int};
  Type *read_type =
      audio_mir_fn_type(audio->arena, read_params,
                        sizeof(read_params) / sizeof(read_params[0]), &t_num);
  MirValueId read_fn = audio_mir_extern_ref(b, "ylc_read_inlet_node_lane_i32",
                                            read_type, audio->app);
  MirValueId read_args[] = {
      inlet,
      audio->frame_param,
      mir_const_int(b, &t_int, audio->app, lane),
  };
  return mir_call_value(b, &t_num, audio->app, read_fn, read_type, read_args,
                        sizeof(read_args) / sizeof(read_args[0]));
}

/* Emits the body of the synth's `frame_fn` -- the engine `frame_perform`
   entry, also used inside the block loop. It:
     - reads each input child node's current sample
   (`ylc_read_inlet_node_lane_i32`) for this frame,
     - calls the synth `kernel_fn` with `[node, state, frame, spf, <inputs>]`,
     - writes the resulting sample(s) to the node's output buffer
       (`ylc_get_output_buf`), scattering multi-lane (tuple) results to
       `output[frame*lanes + lane]`. */
static void audio_mir_emit_frame_adapter(AudioCompileCtx *audio) {
  MirBuilder *b = audio->frame_builder;
  audio->node_param = audio->frame_fn->params.items[0].value;
  audio->state_param = audio->frame_fn->params.items[1].value;
  audio->inputs_param = audio->frame_fn->params.items[2].value;
  audio->frame_param = audio->frame_fn->params.items[3].value;
  audio->spf_param = audio->frame_fn->params.items[4].value;

  size_t input_count = audio->bundle ? (size_t)audio->bundle->num_inputs : 0;
  size_t kernel_argc = input_count + 4;
  MirValueId kernel_args[kernel_argc];

  kernel_args[0] = audio->node_param;
  kernel_args[1] = audio->state_param;
  kernel_args[2] = audio->frame_param;
  kernel_args[3] = audio->spf_param;
  for (size_t i = 0; i < input_count; i++) {
    Type *formal = i + 4 < audio->kernel_fn->params.len
                       ? audio->kernel_fn->params.items[i + 4].type
                       : &t_num;
    AudioParam *param = &audio->bundle->params[i];
    if (param->kind == AUDIO_PARAM_BUFFER) {
      MirValueId slot =
          audio_mir_state_slot_ptr(audio, b, audio->app, audio->state_param,
                                   param->state_offset, formal);
      kernel_args[i + 4] = mir_ptr_load(b, formal, audio->app, slot);
      continue;
    }
    if (audio_mir_is_tuple_type(formal)) {
      MirValueIdVec lanes = {0};
      for (int lane = 0; lane < formal->data.T_CONS.num_args; lane++) {
        MirValueId sample =
            audio_mir_read_frame_input_lane(audio, param->input_index, lane);
        if (sample == MIR_NO_VALUE) {
          break;
        }
        mir_value_id_vec_push(audio->arena, &lanes, sample);
      }
      if (lanes.len != (size_t)formal->data.T_CONS.num_args) {
        kernel_args[i + 4] = MIR_NO_VALUE;
        continue;
      }
      kernel_args[i + 4] = mir_tuple(b, formal, audio->app, lanes);
      continue;
    }

    kernel_args[i + 4] =
        audio_mir_read_frame_input_lane(audio, param->input_index, 0);
  }

  Type *kernel_result_type = fn_return_type(audio->kernel_fn->type);
  MirValueId kernel_ref =
      mir_fn_ref(b, audio->kernel_fn->type, audio->app, audio->kernel_fn);
  MirValueId sample =
      mir_call_value(b, kernel_result_type, audio->app, kernel_ref,
                     audio->kernel_fn->type, kernel_args, kernel_argc);

  if (sample != MIR_NO_VALUE && kernel_result_type &&
      kernel_result_type->kind != T_VOID) {
    Type *output_params[] = {&t_ptr};
    Type *output_type =
        audio_mir_fn_type(audio->arena, output_params,
                          sizeof(output_params) / sizeof(output_params[0]),
                          audio->ptr_double_type);
    MirValueId output_fn =
        audio_mir_extern_ref(b, "ylc_get_output_buf", output_type, audio->app);
    MirValueId output_buf =
        mir_call_value(b, audio->ptr_double_type, audio->app, output_fn,
                       output_type, (MirValueId[]){audio->node_param}, 1);

    if (audio_mir_is_tuple_type(kernel_result_type) &&
        kernel_result_type->data.T_CONS.args &&
        kernel_result_type->data.T_CONS.num_args > 0) {
      int lanes = kernel_result_type->data.T_CONS.num_args;
      MirValueId lane_count = mir_const_int(b, &t_int, audio->app, lanes);
      MirValueId frame_base =
          mir_imul(b, &t_int, audio->app, audio->frame_param, lane_count);
      for (int lane = 0; lane < lanes; lane++) {
        Type *lane_type = kernel_result_type->data.T_CONS.args[lane]
                              ? kernel_result_type->data.T_CONS.args[lane]
                              : &t_num;
        MirValueId lane_sample =
            mir_tuple_get(b, lane_type, audio->app, sample, (size_t)lane);
        if (lane_type->kind != T_NUM) {
          lane_sample =
              mir_primitive_cast(b, lane_type, &t_num, audio->app, lane_sample);
        }
        MirValueId lane_offset = frame_base;
        if (lane > 0) {
          lane_offset = mir_iadd(b, &t_int, audio->app, frame_base,
                                 mir_const_int(b, &t_int, audio->app, lane));
        }
        MirValueId out_ptr = mir_ptr_offset(
            b, audio->ptr_double_type, audio->app, output_buf, lane_offset);
        mir_ptr_store(b, audio->app, out_ptr, lane_sample);
      }
    } else {
      if (kernel_result_type->kind != T_NUM) {
        sample = mir_primitive_cast(b, kernel_result_type, &t_num, audio->app,
                                    sample);
      }
      MirValueId out_ptr = mir_ptr_offset(b, audio->ptr_double_type, audio->app,
                                          output_buf, audio->frame_param);
      if (out_ptr != MIR_NO_VALUE && sample != MIR_NO_VALUE) {
        mir_ptr_store(b, audio->app, out_ptr, sample);
      }
    }
  }

  mir_builder_set_return(b, mir_const_void(b, &t_void, audio->app));
}

static void audio_mir_emit_bind_buf(MirBuilder *b, Ast *origin, MirValueId node,
                                    int param, int state_offset,
                                    Type *buffer_type, MirValueId buffer) {
  Type *params[] = {&t_ptr, &t_int, &t_int, buffer_type};
  Type *type = audio_mir_fn_type(b->fn->arena, params,
                                 sizeof(params) / sizeof(params[0]), &t_void);
  MirValueId fn = audio_mir_extern_ref(b, "bind_buf", type, origin);
  MirValueId args[] = {
      node,
      mir_const_int(b, &t_int, origin, param),
      mir_const_int(b, &t_int, origin, state_offset),
      buffer,
  };
  mir_call_value(b, &t_void, origin, fn, type, args,
                 sizeof(args) / sizeof(args[0]));
}

// Node metadata prefixes the signal map with the synth name.
// Constructor maps include resources and have no prefix.
static MirValueId audio_name_table(MirBuilder *b, Ast *origin, const char *name,
                                   const char **names, AudioParam *params,
                                   int count) {
  size_t len = name ? strlen(name) + 1 : 0;
  for (int i = 0; i < count; i++) {
    len += strlen(names[i]) + 1;
  }

  char table[len + 1];
  size_t offset = 0;
  for (int i = name ? -1 : 0; i < count; i++) {
    if (i >= 0 && params && params[i].kind != AUDIO_PARAM_SIGNAL) {
      continue;
    }
    const char *entry = i < 0 ? name : names[i];
    size_t size = strlen(entry);
    memcpy(table + offset, entry, size);
    offset += size;
    table[offset++] = PMAP_SEPARATOR;
  }
  table[offset] = '\0';
  return mir_const_string(b, &t_ptr, origin, table, offset);
}

static void audio_mir_emit_constructor(AudioCompileCtx *audio) {
  MirBuilder *b = audio->cons_builder;
  Type *create_params[] = {audio->frame_fn->type, &t_int, &t_int, &t_int,
                           &t_ptr};
  Type *create_type = audio_mir_fn_type(
      audio->arena, create_params,
      sizeof(create_params) / sizeof(create_params[0]), &t_ptr);
  MirValueId create_fn = audio_mir_extern_ref(b, "ylc_create_audio_frame_node",
                                              create_type, audio->app);
  MirValueId frame_ref =
      mir_fn_ref(b, audio->frame_fn->type, audio->app, audio->frame_fn);
  const char *meta =
      audio->bundle && audio->bundle->name ? audio->bundle->name : "audio";
  MirValueId meta_str =
      audio_name_table(b, audio->app, meta, audio->bundle->param_names,
                      audio->bundle->params, audio->bundle->num_inputs);
  MirValueId create_args[] = {
      frame_ref,
      mir_const_int(b, &t_int, audio->app,
                    audio->bundle ? audio->bundle->signal_count : 0),
      mir_const_int(b, &t_int, audio->app,
                    audio_mir_kernel_output_lanes(audio->kernel_fn)),
      mir_const_int(b, &t_int, audio->app,
                    audio->bundle ? audio->bundle->state_bytes : 0),
      meta_str,
  };
  MirValueId node =
      mir_call_value(b, &t_ptr, audio->app, create_fn, create_type, create_args,
                     sizeof(create_args) / sizeof(create_args[0]));
  audio_set_callbacks(b, audio->arena, audio->app, node, audio->init_fn,
                      audio->bundle->block_fn);

  Type *state_params[] = {&t_ptr};
  Type *state_type = audio_mir_fn_type(
      audio->arena, state_params,
      sizeof(state_params) / sizeof(state_params[0]), audio->ptr_char_type);
  MirValueId state_fn = audio_mir_extern_ref(b, "ylc_audio_node_inline_state",
                                             state_type, audio->app);
  MirValueId state =
      mir_call_value(b, audio->ptr_char_type, audio->app, state_fn, state_type,
                     (MirValueId[]){node}, 1);
  MirValueId init_ref =
      mir_fn_ref(b, audio->init_fn->type, audio->app, audio->init_fn);
  mir_call_value(b, &t_void, audio->app, init_ref, audio->init_fn->type,
                 (MirValueId[]){state}, 1);

  size_t input_count = audio->bundle ? (size_t)audio->bundle->num_inputs : 0;
  if (input_count > 0) {
    Type *plug_params[] = {&t_int, &t_ptr, &t_ptr};
    Type *plug_type = audio_mir_fn_type(
        audio->arena, plug_params, sizeof(plug_params) / sizeof(plug_params[0]),
        &t_void);
    MirValueId plug_ref =
        audio_mir_extern_ref(b, "node_connect_input", plug_type, audio->app);
    for (size_t i = 0; i < input_count && i < audio->cons_fn->params.len; i++) {
      MirParam *param = &audio->cons_fn->params.items[i];
      AudioParam *plan = &audio->bundle->params[i];
      if (plan->kind == AUDIO_PARAM_BUFFER) {
        audio_mir_emit_bind_buf(b, audio->app, node, (int)i,
                                (int)plan->state_offset, param->type,
                                param->value);
        continue;
      }
      MirValueId input_node =
          audio_mir_value_as_node(b, audio->app, param->value, param->type);

      MirValueId plug_args[] = {
          mir_const_int(b, &t_int, audio->app, plan->input_index),
          node,
          input_node,
      };
      mir_call_value(b, &t_void, audio->app, plug_ref, plug_type, plug_args,
                     sizeof(plug_args) / sizeof(plug_args[0]));
    }
  }

  mir_builder_set_return(b, node);
}

static void audio_mir_emit_local_constructor(AudioCompileCtx *audio) {
  if (!audio || !audio->cons_builder || !audio->cons_fn ||
      audio->cons_fn->params.len < 2) {
    return;
  }

  MirBuilder *b = audio->cons_builder;
  MirValueId parent_state = audio->cons_fn->params.items[0].value;
  MirValueId state_offset = audio->cons_fn->params.items[1].value;
  MirValueId state = mir_ptr_offset(b, audio->ptr_char_type, audio->app,
                                    parent_state, state_offset);
  Type *ret_type = fn_return_type(audio->cons_fn->type);
  if (state != MIR_NO_VALUE && ret_type &&
      !types_equal(ret_type, audio->ptr_char_type)) {
    state = mir_primitive_cast(b, audio->ptr_char_type, ret_type, audio->app,
                               state);
  }
  if (state == MIR_NO_VALUE) {
    state = mir_const_undef(b, ret_type ? ret_type : audio->ptr_char_type,
                            audio->app);
  }
  mir_builder_set_return(b, state);
}

static bool audio_mir_bundle_opt_ctx_init(AudioBundleOptCtx *opt,
                                          AudioCompileCtx *audio) {
  if (!opt || !audio || !audio->program || !audio->bundle_fns_len) {
    return false;
  }

  *opt = (AudioBundleOptCtx){
      .program = audio->program,
      .arena = audio->arena,
      .cons_fn = audio->cons_fn,
      .init_fn = audio->init_fn,
      .kernel_fn = audio->kernel_fn,
      .frame_fn = audio->frame_fn,
      .fns = audio->bundle_fns,
      .fns_len = audio->bundle_fns_len,
  };
  return opt->cons_fn && opt->init_fn && opt->kernel_fn;
}

static void audio_mir_bundle_constant_fold(AudioBundleOptCtx *opt) {
  if (!opt) {
    return;
  }

  // Stub pass entry: this sees cons/init/kernel/frame together, so constants
  // captured in cons can later be propagated into init/kernel/frame before
  // LLVM.
  for (size_t i = 0; i < opt->fns_len; i++) {
    (void)opt->fns[i];
  }
}

static void audio_mir_bundle_inline_kernels(AudioBundleOptCtx *opt) {
  if (!opt) {
    return;
  }

  // Stub pass entry: nested synth kernel calls are emitted as direct MIR calls,
  // so this can inline them before whole-program MIR/LLVM lowering.
  (void)opt->kernel_fn;
  (void)opt->frame_fn;
}

static void audio_mir_optimize_bundle(AudioCompileCtx *audio) {
  AudioBundleOptCtx opt;
  if (!audio_mir_bundle_opt_ctx_init(&opt, audio)) {
    return;
  }

  audio_mir_bundle_constant_fold(&opt);
  audio_mir_bundle_inline_kernels(&opt);
}

static void audio_mir_emit_synth_stubs(MirAudioSynthBuildCtx *ctx) {
  AudioCompileCtx audio;
  audio_mir_compile_ctx_init(&audio, ctx);

  audio_mir_emit_kernel(&audio);
  for (int i = 0; i < ctx->num_inputs; i++) {
    if (ctx->params[i].kind != AUDIO_PARAM_BUFFER) {
      continue;
    }
    AudioStateSlot *slot = audio_mir_reserve_state_slot(
        &audio, ctx->ctor_fn->params.items[i].type, sizeof(void *),
        __alignof__(void *), "buffer.ref");
    if (slot) {
      ctx->params[i].state_offset = slot->offset;
    }
  }
  audio_mir_emit_init(&audio);
  audio_mir_emit_frame_adapter(&audio);
  audio_mir_emit_constructor(&audio);
  audio_mir_optimize_bundle(&audio);
}

static void audio_mir_emit_local_synth_stubs(MirAudioSynthBuildCtx *ctx) {
  AudioCompileCtx audio;
  audio_mir_compile_ctx_init(&audio, ctx);

  audio_mir_emit_kernel(&audio);
  audio_mir_emit_init(&audio);
  audio_mir_emit_local_constructor(&audio);
  audio_mir_optimize_bundle(&audio);
}

static bool audio_mir_in_audio_context(MirCtx *ctx) {
  return ctx && ctx->extension_kind &&
         strcmp(ctx->extension_kind, MIR_AUDIO_CONTEXT_KIND) == 0;
}

static MirValueId MirCompileAudioNodeBuiltinHandler(MirBuilder *builder,
                                                    Ast *app, MirCtx *ctx,
                                                    MirBuiltinSymbol *symbol) {
  if (!symbol || symbol->kind != MIR_BUILTIN_SYMBOL_EXTENSION ||
      symbol->handler != MirCompileAudioNodeBuiltinHandler) {
    return MIR_NO_VALUE;
  }
  const char *node_ctor = audio_mir_osc_node_ctor_name(symbol->name);
  if (!node_ctor) {
    return MIR_NO_VALUE;
  }

  Ast *freq_ast = app->data.AST_APPLICATION.args;
  MirValueId freq = mir_expr(builder, freq_ast, ctx);
  Type *freq_type = freq_ast && freq_ast->type ? freq_ast->type : &t_num;
  MirValueId input = audio_mir_value_as_node(builder, app, freq, freq_type);
  app->type = &t_ptr;
  return audio_mir_call_unary_node(builder, app, node_ctor, input);
}

static MirValueId
audio_mir_call_synth_outside_context(MirBuilder *builder, Ast *app, MirCtx *ctx,
                                     MirAudioSynthSymbol *synth) {
  if (!builder || !builder->program || !builder->fn || !app || !synth ||
      !synth->ctor_fn) {
    return MIR_NO_VALUE;
  }
  if (synth->scope == AUDIO_SYNTH_LOCAL) {
    fprintf(stderr,
            "audio_jit: local audio function `%s` cannot escape its enclosing "
            "@Audio function\n",
            synth->name ? synth->name : "<anonymous>");
    return MIR_NO_VALUE;
  }

  size_t argc = audio_mir_application_value_arg_count(app);
  if (argc != (size_t)synth->num_inputs) {
    fprintf(stderr, "audio_jit: apply all synth constructor arguments; "
                    "host partial application is not supported\n");
    builder->program->had_error = true;
    return mir_const_undef(builder, app->type, app);
  }

  MirValueId *args =
      argc ? mir_arena_alloc(builder->fn->arena, sizeof(MirValueId) * argc,
                             __alignof__(MirValueId))
           : NULL;
  if (argc && !args) {
    return MIR_NO_VALUE;
  }

  bool has_node_arg = false;
  for (size_t i = 0; i < argc; i++) {
    Ast *arg_ast = app->data.AST_APPLICATION.args + i;
    args[i] = mir_expr(builder, arg_ast, ctx);
    if (args[i] == MIR_NO_VALUE) {
      return MIR_NO_VALUE;
    }
    Type *arg_type = mir_function_value_type(builder->fn, args[i]);
    if (!arg_type) {
      arg_type = arg_ast ? arg_ast->type : NULL;
    }
    if ((synth->params[i].kind == AUDIO_PARAM_BUFFER &&
         (!arg_type || !is_pointer_type(arg_type))) ||
        (synth->params[i].kind == AUDIO_PARAM_SIGNAL &&
         is_buffer_ref(arg_type))) {
      fprintf(stderr, "audio_jit: BufferRef requires a pointer resource, "
                      "not a numeric signal\n");
      builder->program->had_error = true;
      return mir_const_undef(builder, &t_ptr, app);
    }
    if (audio_mir_is_ptr_type(arg_type) && !is_buffer_ref(arg_type)) {
      has_node_arg = true;
    }
  }

  app->type = &t_ptr;

  if (has_node_arg) {
    Type *create_params[] = {synth->frame_fn->type, &t_int, &t_int, &t_int,
                             &t_ptr};
    Type *create_type = audio_mir_fn_type(
        builder->fn->arena, create_params,
        sizeof(create_params) / sizeof(create_params[0]), &t_ptr);
    MirValueId create_fn = audio_mir_extern_ref(
        builder, "ylc_create_audio_frame_node", create_type, app);
    MirValueId frame_ref =
        mir_fn_ref(builder, synth->frame_fn->type, app, synth->frame_fn);
    const char *meta_name = synth->name ? synth->name : "audio";
    MirValueId meta =
        audio_name_table(builder, app, meta_name, synth->param_names,
                        synth->params, synth->num_inputs);
    MirValueId input_count_value =
        mir_const_int(builder, &t_int, app, synth->signal_count);
    MirValueId output_lanes = mir_const_int(
        builder, &t_int, app, audio_mir_kernel_output_lanes(synth->kernel_fn));
    MirValueId state_bytes =
        mir_const_int(builder, &t_int, app, synth->state_bytes);
    MirValueId create_args[] = {frame_ref, input_count_value, output_lanes,
                                state_bytes, meta};
    MirValueId node = mir_call_value(
        builder, &t_ptr, app, create_fn, create_type, create_args,
        sizeof(create_args) / sizeof(create_args[0]));
    if (node == MIR_NO_VALUE) {
      return MIR_NO_VALUE;
    }
    audio_set_callbacks(builder, builder->fn->arena, app, node, synth->init_fn,
                        synth->block_fn);

    Type *state_params[] = {&t_ptr};
    Type *state_type =
        audio_mir_fn_type(builder->fn->arena, state_params,
                          sizeof(state_params) / sizeof(state_params[0]),
                          audio_mir_ptr_to(builder->fn->arena, &t_char));
    MirValueId state_fn = audio_mir_extern_ref(
        builder, "ylc_audio_node_inline_state", state_type, app);
    MirValueId state_args[] = {node};
    MirValueId state = mir_call_value(builder, fn_return_type(state_type), app,
                                      state_fn, state_type, state_args, 1);
    MirValueId init_ref =
        mir_fn_ref(builder, synth->init_fn->type, app, synth->init_fn);
    MirValueId init_args[] = {state};
    mir_call_value(builder, &t_void, app, init_ref, synth->init_fn->type,
                   init_args, 1);

    Type *plug_params[] = {&t_int, &t_ptr, &t_ptr};
    Type *plug_type = audio_mir_fn_type(
        builder->fn->arena, plug_params,
        sizeof(plug_params) / sizeof(plug_params[0]), &t_void);
    MirValueId plug =
        audio_mir_extern_ref(builder, "node_connect_input", plug_type, app);
    size_t input_count = synth->num_inputs > 0 ? (size_t)synth->num_inputs : 0;
    for (size_t i = 0; i < argc && i < input_count; i++) {
      Ast *arg_ast = app->data.AST_APPLICATION.args + i;
      Type *arg_type = mir_function_value_type(builder->fn, args[i]);
      if (!arg_type) {
        arg_type = arg_ast ? arg_ast->type : NULL;
      }
      AudioParam *plan = &synth->params[i];
      if (plan->kind == AUDIO_PARAM_BUFFER) {
        audio_mir_emit_bind_buf(builder, app, node, (int)i,
                                (int)plan->state_offset,
                                arg_type ? arg_type : arg_ast->type, args[i]);
        continue;
      }
      MirValueId input = audio_mir_value_as_node(builder, app, args[i],
                                                 arg_type ? arg_type : &t_num);
      MirValueId input_index =
          mir_const_int(builder, &t_int, app, plan->input_index);
      MirValueId plug_args[] = {input_index, node, input};
      mir_call_value(builder, &t_void, app, plug, plug_type, plug_args,
                     sizeof(plug_args) / sizeof(plug_args[0]));
    }
    return node;
  }

  MirValueId ctor =
      mir_fn_ref(builder, synth->ctor_fn->type, app, synth->ctor_fn);
  return mir_call_value(builder, &t_ptr, app, ctor, synth->ctor_fn->type, args,
                        argc);
}

static MirValueId audio_mir_nested_synth_state(AudioCompileCtx *audio,
                                               MirBuilder *builder, Ast *origin,
                                               MirAudioSynthSymbol *synth,
                                               Type *state_type, int lane,
                                               int lanes,
                                               const char *instance_prefix) {
  if (!audio || !builder || !synth || audio->state_param == MIR_NO_VALUE) {
    return MIR_NO_VALUE;
  }

  size_t state_bytes = synth->state_bytes > 0 ? (size_t)synth->state_bytes : 1;
  const char *slot_base = instance_prefix
                              ? instance_prefix
                              : (synth->name ? synth->name : "sub_synth");
  const char *slot_name =
      lanes > 1 ? mir_arena_printf(audio->arena, "%s.%d", slot_base, lane)
                : slot_base;
  AudioStateSlot *slot =
      audio_mir_reserve_state_slot(audio, &t_char, state_bytes, 8, slot_name);
  if (!slot) {
    return MIR_NO_VALUE;
  }
  Type *init_state_type = synth->init_fn && synth->init_fn->params.len > 0
                              ? synth->init_fn->params.items[0].type
                              : audio->ptr_char_type;
  audio_mir_add_init_call(audio, synth->init_fn, slot->offset, init_state_type,
                          slot_name);

  MirValueId state = audio_mir_state_slot_ptr(
      audio, builder, origin, audio->state_param, slot->offset, &t_char);
  if (state != MIR_NO_VALUE && state_type &&
      state_type != audio->ptr_char_type) {
    state = mir_primitive_cast(builder, audio->ptr_char_type, state_type,
                               origin, state);
  }
  return state;
}

/* Pass stereo inputs together; broadcast a mono value across their channels. */
static MirValueId audio_mir_synth_arg(AudioCompileCtx *audio, Ast *origin,
                                      AudioValue value, int lane,
                                      Type *formal) {
  if (!audio_mir_is_tuple_type(formal)) {
    return audio_mir_lane_as_formal(audio, origin, value, lane, formal);
  }
  if (types_equal(formal, value.type)) {
    return value.value;
  }

  int channels = formal->data.T_CONS.num_args;
  int lanes = audio_mir_value_lane_count(value);
  if (lanes != 1 && lanes != channels) {
    fprintf(stderr, "audio_jit: stereo input has incompatible channels\n");
    return MIR_NO_VALUE;
  }

  MirValueIdVec values = {0};
  for (int i = 0; i < channels; i++) {
    MirValueId sample = audio_mir_lane_as_formal(audio, origin, value, i,
                                                 formal->data.T_CONS.args[i]);
    if (sample == MIR_NO_VALUE) {
      return MIR_NO_VALUE;
    }
    mir_value_id_vec_push(audio->arena, &values, sample);
  }
  return mir_tuple(audio->kernel_builder, formal, origin, values);
}

static AudioValue
audio_mir_apply_audio_synth(AudioCompileCtx *audio, Ast *origin,
                            MirAudioSynthSymbol *synth, AudioValue *bound_args,
                            size_t bound_arg_count, AudioValue *args,
                            size_t arg_count, const char *instance_prefix) {
  if (!audio || !audio->kernel_builder || !audio->mir_ctx || !origin ||
      !synth || !synth->kernel_fn) {
    return AUDIO_VALUE_NULL;
  }

  MirBuilder *builder = audio->kernel_builder;
  MirCtx *ctx = audio->mir_ctx;

  size_t explicit_arg_count = bound_arg_count + arg_count;
  if (explicit_arg_count != (size_t)synth->num_inputs) {
    fprintf(stderr, "audio_jit: audio synth `%s` expected %d args, got %zu\n",
            synth->name ? synth->name : "<anonymous>", synth->num_inputs,
            explicit_arg_count);
    return AUDIO_VALUE_NULL;
  }

  size_t capture_count = synth->capture_count;
  size_t call_value_count = capture_count + explicit_arg_count;
  AudioValue *call_values =
      call_value_count
          ? mir_arena_alloc(audio->arena, sizeof(AudioValue) * call_value_count,
                            __alignof__(AudioValue))
          : NULL;
  if (call_value_count && !call_values) {
    return AUDIO_VALUE_NULL;
  }

  for (size_t i = 0; i < capture_count; i++) {
    Ast *capture = synth->capture_asts && synth->capture_asts[i]
                       ? synth->capture_asts[i]
                       : NULL;
    if (!capture) {
      return AUDIO_VALUE_NULL;
    }
    call_values[i] = audio_mir_expr(audio, capture);
    if (!audio_mir_value_is_valid(call_values[i]) ||
        audio_mir_value_lane_count(call_values[i]) <= 0) {
      fprintf(stderr,
              "audio_jit: failed to lower capture for local audio synth `%s`\n",
              synth->name ? synth->name : "<anonymous>");
      return AUDIO_VALUE_NULL;
    }
  }

  for (size_t i = 0; i < bound_arg_count; i++) {
    call_values[capture_count + i] = bound_args[i];
  }
  for (size_t i = 0; i < arg_count; i++) {
    call_values[capture_count + bound_arg_count + i] = args[i];
  }

  int lanes = 1;
  for (size_t i = 0; i < call_value_count; i++) {
    int count = audio_mir_value_lane_count(call_values[i]);
    if (count <= 0) {
      return AUDIO_VALUE_NULL;
    }
    Type *formal = synth->kernel_fn->params.items[i + 4].type;
    if (!audio_mir_is_tuple_type(formal) && count > lanes) {
      lanes = count;
    }
  }

  MirValueId node =
      audio->node_param != MIR_NO_VALUE ? audio->node_param : MIR_NO_VALUE;
  if (node == MIR_NO_VALUE && !mir_ctx_lookup_value(ctx, "node", &node)) {
    node = mir_const_undef(builder, &t_ptr, origin);
  }
  if (node == MIR_NO_VALUE) {
    return AUDIO_VALUE_NULL;
  }

  Type *state_type =
      synth->kernel_fn->params.len > 1 && synth->kernel_fn->params.items[1].type
          ? synth->kernel_fn->params.items[1].type
          : audio->ptr_char_type;
  Type *result_type = fn_return_type(synth->kernel_fn->type);
  if (!result_type) {
    result_type = origin->type ? origin->type : &t_num;
  }

  size_t total_argc = call_value_count + 4;
  MirValueId kernel = audio_mir_fn_ref(audio, builder, synth->kernel_fn->type,
                                       origin, synth->kernel_fn);
  MirValueId *samples =
      lanes > 1 ? audio_mir_alloc_lane_values(audio, lanes) : NULL;
  if (lanes > 1 && !samples) {
    return AUDIO_VALUE_NULL;
  }

  for (int lane = 0; lane < lanes; lane++) {
    MirValueId state =
        audio_mir_nested_synth_state(audio, builder, origin, synth, state_type,
                                     lane, lanes, instance_prefix);
    if (state == MIR_NO_VALUE) {
      state = mir_const_undef(builder, state_type, origin);
    }

    MirValueId *args = mir_arena_alloc(
        audio->arena, sizeof(MirValueId) * total_argc, __alignof__(MirValueId));
    if (!args || state == MIR_NO_VALUE) {
      return AUDIO_VALUE_NULL;
    }

    args[0] = node;
    args[1] = state;
    args[2] = audio->frame_param != MIR_NO_VALUE
                  ? audio->frame_param
                  : mir_const_undef(builder, &t_int, origin);
    args[3] = audio->spf_param != MIR_NO_VALUE
                  ? audio->spf_param
                  : mir_const_undef(builder, &t_num, origin);

    for (size_t i = 0; i < call_value_count; i++) {
      Type *formal = i + 4 < synth->kernel_fn->params.len
                         ? synth->kernel_fn->params.items[i + 4].type
                         : audio_mir_value_lane_type(call_values[i], lane);
      args[i + 4] =
          audio_mir_synth_arg(audio, origin, call_values[i], lane, formal);
      if (args[i + 4] == MIR_NO_VALUE) {
        return AUDIO_VALUE_NULL;
      }
    }

    MirValueId sample =
        mir_call_value(builder, result_type, origin, kernel,
                       synth->kernel_fn->type, args, total_argc);
    if (sample == MIR_NO_VALUE) {
      return AUDIO_VALUE_NULL;
    }
    if (lanes == 1) {
      if (origin->tag == AST_APPLICATION) {
        origin->type = result_type;
      }
      /* Restore channel lanes without splitting ordinary data tuples. */
      if (synth->output_lanes > 1) {
        int channels = synth->output_lanes;
        MirValueId *values = audio_mir_alloc_lane_values(audio, channels);
        if (!values) {
          return AUDIO_VALUE_NULL;
        }
        for (int i = 0; i < channels; i++) {
          values[i] = mir_tuple_get(builder, result_type->data.T_CONS.args[i],
                                    origin, sample, (size_t)i);
          if (values[i] == MIR_NO_VALUE) {
            return AUDIO_VALUE_NULL;
          }
        }
        return audio_mir_multi_value(audio, origin, result_type, values,
                                     channels);
      }
      return audio_mir_wrap_mir_value(audio, origin, result_type, sample);
    }
    /* Match each expanded input to its output channel, keeping lanes scalar. */
    if (synth->output_lanes > 1) {
      int channel = lane % synth->output_lanes;
      sample = mir_tuple_get(builder, result_type->data.T_CONS.args[channel],
                             origin, sample, (size_t)channel);
      if (sample == MIR_NO_VALUE) {
        return AUDIO_VALUE_NULL;
      }
    }
    samples[lane] = sample;
  }

  if (synth->output_lanes > 1) {
    return audio_mir_multi_value(audio, origin, NULL, samples, lanes);
  }

  Type *preferred_type =
      origin->tag == AST_APPLICATION ? origin->type : result_type;
  return audio_mir_multi_value_typed(audio, origin, preferred_type, result_type,
                                     samples, lanes);
}

static AudioValue audio_mir_apply_mir_callable_value(AudioCompileCtx *audio,
                                                     Ast *origin,
                                                     AudioValue callable,
                                                     AudioValue *args,
                                                     size_t arg_count) {
  if (!audio || !origin || callable.value == MIR_NO_VALUE || !callable.type ||
      callable.type->kind != T_FN || (arg_count && !args)) {
    return AUDIO_VALUE_NULL;
  }

  int lanes = arg_count ? audio_mir_max_lanes(args, arg_count) : 1;
  if (lanes <= 0) {
    return AUDIO_VALUE_NULL;
  }

  Type *result_type = callable.type;
  for (size_t i = 0; i < arg_count && result_type && result_type->kind == T_FN;
       i++) {
    result_type = result_type->data.T_FN.to;
  }
  if (!result_type || result_type->kind == T_FN) {
    return AUDIO_VALUE_NULL;
  }

  MirValueId *results =
      lanes > 1 ? audio_mir_alloc_lane_values(audio, lanes) : NULL;
  if (lanes > 1 && !results) {
    return AUDIO_VALUE_NULL;
  }

  for (int lane = 0; lane < lanes; lane++) {
    MirValueId *call_args =
        arg_count
            ? mir_arena_alloc(audio->arena, sizeof(MirValueId) * arg_count,
                              __alignof__(MirValueId))
            : NULL;
    if (arg_count && !call_args) {
      return AUDIO_VALUE_NULL;
    }

    for (size_t i = 0; i < arg_count; i++) {
      call_args[i] =
          audio_mir_lane_as_formal(audio, origin, args[i], lane,
                                   audio_mir_fn_arg_type(callable.type, i));
      if (call_args[i] == MIR_NO_VALUE) {
        return AUDIO_VALUE_NULL;
      }
    }

    MirValueId result =
        mir_call_value(audio->kernel_builder, result_type, origin,
                       callable.value, callable.type, call_args, arg_count);
    if (result == MIR_NO_VALUE) {
      return AUDIO_VALUE_NULL;
    }
    if (lanes == 1) {
      return audio_mir_wrap_mir_value(audio, origin, result_type, result);
    }
    results[lane] = result;
  }

  return audio_mir_multi_value_typed(audio, origin, origin->type, result_type,
                                     results, lanes);
}

static AudioValue
audio_mir_apply_partial_builtin_values(AudioCompileCtx *audio, Ast *origin,
                                       AudioPartialBuiltin *partial,
                                       AudioValue *args, size_t arg_count) {
  if (!audio || !origin || !partial || !partial->name) {
    return AUDIO_VALUE_NULL;
  }

  int arity = audio_mir_builtin_arity(audio, partial->name);
  size_t total_argc = partial->argc + arg_count;
  if (arity <= 0 || total_argc > (size_t)arity) {
    return AUDIO_VALUE_NULL;
  }

  AudioValue *all_args =
      total_argc
          ? mir_arena_alloc(audio->arena, sizeof(AudioValue) * total_argc,
                            __alignof__(AudioValue))
          : NULL;
  if (total_argc && !all_args) {
    return AUDIO_VALUE_NULL;
  }
  for (size_t i = 0; i < partial->argc; i++) {
    all_args[i] = partial->args[i];
  }
  for (size_t i = 0; i < arg_count; i++) {
    all_args[partial->argc + i] = args[i];
  }

  if (total_argc < (size_t)arity) {
    AudioPartialBuiltin *extended =
        mir_arena_alloc(audio->arena, sizeof(AudioPartialBuiltin),
                        __alignof__(AudioPartialBuiltin));
    if (!extended) {
      return AUDIO_VALUE_NULL;
    }
    *extended = (AudioPartialBuiltin){
        .name = partial->name,
        .type = origin->type,
        .argc = total_argc,
        .args = all_args,
    };
    return (AudioValue){
        .kind = AUDIO_VALUE_PARTIAL_BUILTIN,
        .type = origin->type,
        .value = MIR_NO_VALUE,
        .lanes = 0,
        .vec = NULL,
        .synth = NULL,
        .partial_synth = NULL,
        .partial = extended,
    };
  }

  return audio_mir_emit_builtin_values(audio, origin, partial->name, all_args,
                                       total_argc);
}

static AudioValue audio_mir_apply_audio_value(AudioCompileCtx *audio,
                                              Ast *origin, AudioValue callable,
                                              AudioValue *args,
                                              size_t arg_count,
                                              const char *instance_prefix) {
  switch (callable.kind) {
  case AUDIO_VALUE_SYNTH:
    return audio_mir_apply_audio_synth(audio, origin, callable.synth, NULL, 0,
                                       args, arg_count, instance_prefix);
  case AUDIO_VALUE_PARTIAL_SYNTH:
    return audio_mir_apply_audio_synth(
        audio, origin, callable.partial_synth->synth,
        callable.partial_synth->args, callable.partial_synth->argc, args,
        arg_count, instance_prefix);
  case AUDIO_VALUE_PARTIAL_BUILTIN:
    return audio_mir_apply_partial_builtin_values(
        audio, origin, callable.partial, args, arg_count);
  case AUDIO_VALUE_MIR:
    return audio_mir_apply_mir_callable_value(audio, origin, callable, args,
                                              arg_count);
  default:
    return AUDIO_VALUE_NULL;
  }
}

static AudioValue
audio_mir_emit_synth_in_audio_context(AudioCompileCtx *audio, Ast *app,
                                      MirAudioSynthSymbol *synth) {
  if (!synth) {
    return AUDIO_VALUE_NULL;
  }

  size_t argc;
  AudioValue *args = audio_mir_lower_app_args(audio, app, &argc);
  if (argc && !args) {
    return AUDIO_VALUE_NULL;
  }

  AudioValue callable =
      audio_mir_synth_value(app->data.AST_APPLICATION.function
                                ? app->data.AST_APPLICATION.function->type
                                : app->type,
                            synth);
  return audio_mir_apply_audio_value(audio, app, callable, args, argc, NULL);
}

static MirValueId
audio_mir_call_synth_in_audio_context(MirBuilder *builder, Ast *app,
                                      MirCtx *ctx, MirAudioSynthSymbol *synth) {
  (void)builder;
  if (!audio_mir_in_audio_context(ctx)) {
    return MIR_NO_VALUE;
  }

  AudioCompileCtx *audio = (AudioCompileCtx *)ctx->extension_data;
  AudioValue value = audio_mir_emit_synth_in_audio_context(audio, app, synth);
  return audio_mir_value_is_valid(value) ? value.value : MIR_NO_VALUE;
}

static MirValueId MirAudioSynthSymbolHandler(MirBuilder *builder, Ast *app,
                                             MirCtx *ctx, MirSymbol *symbol) {

  MirAudioSynthSymbol *synth = symbol->as.custom.data;
  if (audio_mir_in_audio_context(ctx)) {
    return audio_mir_call_synth_in_audio_context(builder, app, ctx, synth);
  }
  return audio_mir_call_synth_outside_context(builder, app, ctx, synth);
}

static MirAudioSynthSymbol *
audio_mir_resolve_synth_symbol_arg(MirBuilder *builder, Ast *arg, MirCtx *ctx) {
  if (!builder || !arg || !ctx) {
    return NULL;
  }

  MirSymbol *symbol = mir_resolve_ast_symbol(builder, arg, ctx);
  if (!symbol || symbol->kind != MIR_SYMBOL_CUSTOM ||
      symbol->as.custom.handler != MirAudioSynthSymbolHandler) {
    return NULL;
  }

  return (MirAudioSynthSymbol *)symbol->as.custom.data;
}

static MirFunction *
audio_mir_build_voice_allocator(MirBuilder *builder, Ast *origin,
                                MirAudioSynthSymbol *synth) {
  if (!builder || !builder->program || !builder->fn || !synth ||
      !synth->init_fn || !synth->kernel_fn || !synth->frame_fn) {
    return NULL;
  }

  for (int i = 0; i < synth->num_inputs; i++) {
    if (synth->params && synth->params[i].kind == AUDIO_PARAM_BUFFER) {
      fprintf(stderr,
              "audio_jit: buffer voice arrays require bound references\n");
      builder->program->had_error = true;
      return NULL;
    }
  }
  static unsigned counter = 0;
  MirArena *arena = builder->fn->arena;
  Type *params[] = {&t_int};
  Type *allocator_type = audio_mir_fn_type(arena, params, 1, &t_ptr);
  if (!allocator_type) {
    return NULL;
  }

  const char *synth_name = synth->name ? synth->name : "anonymous";
  const char *name = mir_arena_printf(arena, "$$audio.voice_array.%s.%u",
                                      synth_name, counter++);
  MirFunction *fn =
      mir_program_add_function(builder->program, name, allocator_type, origin);
  MirBlock *entry = fn ? mir_function_add_block(fn, "entry") : NULL;
  if (!fn || !entry) {
    return NULL;
  }

  MirBuilder wrapper;
  mir_builder_init(&wrapper, builder->program, fn);
  mir_builder_position_at_end(&wrapper, entry);

  if (mir_function_add_param(fn, "i", &t_int, origin) == MIR_NO_VALUE) {
    mir_builder_set_unreachable(&wrapper);
    return fn;
  }

  Type *create_params[] = {synth->frame_fn->type, &t_int, &t_int, &t_int,
                           &t_ptr};
  Type *create_type = audio_mir_fn_type(
      arena, create_params, sizeof(create_params) / sizeof(create_params[0]),
      &t_ptr);
  MirValueId create_fn = audio_mir_extern_ref(
      &wrapper, "ylc_create_audio_frame_node", create_type, origin);
  MirValueId frame_ref =
      mir_fn_ref(&wrapper, synth->frame_fn->type, origin, synth->frame_fn);
  const char *meta_name = synth->name ? synth->name : "audio";
  MirValueId meta =
      audio_name_table(&wrapper, origin, meta_name, synth->param_names,
                      synth->params, synth->num_inputs);
  MirValueId create_args[] = {
      frame_ref,
      mir_const_int(&wrapper, &t_int, origin, synth->num_inputs),
      mir_const_int(&wrapper, &t_int, origin,
                    audio_mir_kernel_output_lanes(synth->kernel_fn)),
      mir_const_int(&wrapper, &t_int, origin, synth->state_bytes),
      meta,
  };
  MirValueId node =
      mir_call_value(&wrapper, &t_ptr, origin, create_fn, create_type,
                     create_args, sizeof(create_args) / sizeof(create_args[0]));
  if (node != MIR_NO_VALUE) {
    audio_set_callbacks(&wrapper, arena, origin, node, synth->init_fn,
                        synth->block_fn);
    Type *state_params[] = {&t_ptr};
    Type *state_type = audio_mir_fn_type(
        arena, state_params, sizeof(state_params) / sizeof(state_params[0]),
        audio_mir_ptr_to(arena, &t_char));
    MirValueId state_fn = audio_mir_extern_ref(
        &wrapper, "ylc_audio_node_inline_state", state_type, origin);
    MirValueId state =
        mir_call_value(&wrapper, fn_return_type(state_type), origin, state_fn,
                       state_type, (MirValueId[]){node}, 1);
    MirValueId init_ref =
        mir_fn_ref(&wrapper, synth->init_fn->type, origin, synth->init_fn);
    mir_call_value(&wrapper, &t_void, origin, init_ref, synth->init_fn->type,
                   (MirValueId[]){state}, 1);

    if (synth->num_inputs > 0) {
      Type *scalar_params[] = {&t_num};
      Type *scalar_type = audio_mir_fn_type(
          arena, scalar_params,
          sizeof(scalar_params) / sizeof(scalar_params[0]), &t_ptr);
      MirValueId scalar_ref = audio_mir_extern_ref(
          &wrapper, "ylc_audio_graph_create_scalar_node", scalar_type, origin);
      Type *plug_params[] = {&t_int, &t_ptr, &t_ptr};
      Type *plug_type = audio_mir_fn_type(
          arena, plug_params, sizeof(plug_params) / sizeof(plug_params[0]),
          &t_void);
      MirValueId plug_ref = audio_mir_extern_ref(&wrapper, "node_connect_input",
                                                 plug_type, origin);
      for (int input = 0; input < synth->num_inputs && input < MAX_INPUTS;
           ++input) {
        MirValueId scalar =
            mir_call_value(&wrapper, &t_ptr, origin, scalar_ref, scalar_type,
                           (MirValueId[]){
                               mir_const_double(&wrapper, &t_num, origin, 0.0),
                           },
                           1);
        mir_call_value(&wrapper, &t_void, origin, plug_ref, plug_type,
                       (MirValueId[]){
                           mir_const_int(&wrapper, &t_int, origin, input),
                           node,
                           scalar,
                       },
                       3);
      }
    }
  }
  if (node != MIR_NO_VALUE) {
    mir_builder_set_return(&wrapper, node);
  } else {
    mir_builder_set_unreachable(&wrapper);
  }

  return fn;
}

MirValueId ylc_audio_jit_emit_synth_voice_array(MirBuilder *builder, Ast *app,
                                                MirCtx *ctx, Ast *size_ast,
                                                Ast *synth_ast) {
  if (!builder || !builder->fn || !app || !size_ast || !synth_ast) {
    return MIR_NO_VALUE;
  }

  MirAudioSynthSymbol *synth =
      audio_mir_resolve_synth_symbol_arg(builder, synth_ast, ctx);
  if (!synth) {
    fprintf(
        stderr,
        "audio_jit: voice array allocation expects an @Audio synth symbol\n");
    return MIR_NO_VALUE;
  }

  MirValueId size = mir_expr(builder, size_ast, ctx);
  MirFunction *allocator = audio_mir_build_voice_allocator(builder, app, synth);
  if (size == MIR_NO_VALUE || !allocator) {
    return MIR_NO_VALUE;
  }

  MirValueId allocator_ref =
      mir_fn_ref(builder, allocator->type, app, allocator);
  return mir_emit_construct_ops2(builder, MIR_CONSTRUCT_ARRAY_FILL, app->type,
                                 app, size, allocator_ref);
}

static bool audio_mir_bind_synth_symbol(MirAudioSynthBuildCtx *ctx,
                                        MirCtx *mir_ctx) {
  if (!ctx || !ctx->arena || !mir_ctx || !ctx->name || !ctx->ctor_fn ||
      !ctx->init_fn || !ctx->kernel_fn || !ctx->frame_fn) {
    return false;
  }

  MirAudioSynthSymbol *synth =
      audio_mir_make_synth_symbol(ctx->arena, ctx, AUDIO_SYNTH_EXPORTED);
  if (!synth) {
    return false;
  }

  return mir_ctx_bind_export_custom_symbol(ctx->program, mir_ctx, ctx->name,
                                           ctx->ctor_fn->type, ctx->app,
                                           MirAudioSynthSymbolHandler, synth);
}

static MirValueId MirCompileAudioHandler(MirBuilder *builder, Ast *app,
                                         MirCtx *ctx,
                                         MirBuiltinSymbol *symbol) {
  if (!builder || !builder->program || !app || app->tag != AST_APPLICATION ||
      app->data.AST_APPLICATION.len < 1) {
    return MIR_NO_VALUE;
  }

  Ast *source = app->data.AST_APPLICATION.args;
  Ast *audio_lambda = audio_mir_source_lambda(source);
  if (!audio_lambda) {
    fprintf(stderr, "audio_jit: @Audio expects a lambda\n");
    return MIR_NO_VALUE;
  }

  MirArena *arena = audio_mir_bundle_arena(builder);
  MirAudioSynthBuildCtx audio_ctx = {
      .program = builder->program,
      .arena = arena,
      .app = app,
      .lambda = audio_lambda,
      .parent_ctx = ctx,
      .name = audio_mir_lambda_name(arena, audio_lambda, source),
      .num_inputs = audio_mir_lambda_input_count(audio_lambda),
      .state_bytes = 0,
  };

  if (!audio_mir_build_synth_functions(&audio_ctx)) {
    fprintf(stderr, "audio_jit: failed to build MIR synth function stubs\n");
    return MIR_NO_VALUE;
  }

  audio_mir_emit_synth_stubs(&audio_ctx);
  if (!audio_mir_bind_synth_symbol(&audio_ctx, ctx)) {
    fprintf(stderr, "audio_jit: failed to bind MIR synth symbol\n");
    return MIR_NO_VALUE;
  }

  app->type = audio_ctx.ctor_fn->type;
  return mir_fn_ref(builder, audio_ctx.ctor_fn->type, app, audio_ctx.ctor_fn);
}

/* `pmap <synth>` -> `String -> Int` mapping ctor param names to their input
   order (`kick_pmap "freq"` == 0, aligned with set_input_scalar indices).
   Emits a wrapper fn that calls `ylc_pmap_lookup` with a baked-in name table.
   Unknown names return -1. */
static MirValueId MirCompilePmapHandler(MirBuilder *builder, Ast *app,
                                        MirCtx *ctx, MirBuiltinSymbol *symbol) {
  (void)symbol;
  if (!builder || !builder->program || !app || app->tag != AST_APPLICATION ||
      app->data.AST_APPLICATION.len != 1) {
    return MIR_NO_VALUE;
  }

  MirAudioSynthSymbol *synth = audio_mir_resolve_synth_symbol_arg(
      builder, app->data.AST_APPLICATION.args, ctx);
  if (!synth || !synth->ctor_fn) {
    return MIR_NO_VALUE;
  }

  MirArena *arena = audio_mir_bundle_arena(builder);
  if (!arena) {
    return MIR_NO_VALUE;
  }

  int count = synth->metadata.count;
  static unsigned pmap_counter = 0;
  const char *fn_name = mir_arena_printf(
      arena, "__ylc_pmap_%s_%u", synth && synth->name ? synth->name : "unknown",
      pmap_counter++);

  Type *params[] = {&t_string};
  Type *callable_type = audio_mir_fn_type(arena, params, 1, &t_int);
  Type *fn_type = callable_type;
  bool result_is_closure = app->type && is_closure(app->type);
  if (result_is_closure) {
    fn_type = audio_mir_fn_type(arena, NULL, 0, callable_type);
    if (!fn_type) {
      return MIR_NO_VALUE;
    }
    fn_type->data.T_FN.from = app->type->closure_meta;
  }
  if (!fn_type) {
    return MIR_NO_VALUE;
  }

  MirFunction *fn = mir_program_add_function_arena(builder->program, fn_name,
                                                   fn_type, app, arena);
  MirBlock *entry = fn ? mir_function_add_block(fn, "entry") : NULL;
  if (!fn || !entry) {
    return MIR_NO_VALUE;
  }

  if (result_is_closure &&
      mir_function_add_param(fn, "$env", app->type->closure_meta, app) ==
          MIR_NO_VALUE) {
    return MIR_NO_VALUE;
  }
  MirValueId name = mir_function_add_param(fn, "name", &t_string, app);

  MirBuilder wb;
  mir_builder_init(&wb, builder->program, fn);
  mir_builder_position_at_end(&wb, entry);

  MirValueId index;
  if (name == MIR_NO_VALUE) {
    index = mir_const_int(&wb, &t_int, app, -1);
  } else {
    Type *lookup_params[] = {&t_ptr, &t_int, &t_string};
    Type *lookup_type = audio_mir_fn_type(arena, lookup_params, 3, &t_int);
    MirValueId lookup =
        audio_mir_extern_ref(&wb, "ylc_pmap_lookup", lookup_type, app);
    MirValueId table_ref = audio_name_table(
        &wb, app, NULL, synth->metadata.param_names, NULL, count);
    MirValueId count_ref = mir_const_int(&wb, &t_int, app, count);
    index = mir_call_value(&wb, &t_int, app, lookup, lookup_type,
                           (MirValueId[]){table_ref, count_ref, name}, 3);
  }
  if (index == MIR_NO_VALUE) {
    return MIR_NO_VALUE;
  }

  mir_builder_set_return(&wb, index);
  MirValueId fn_ref = mir_fn_ref(builder, fn_type, app, fn);
  if (!result_is_closure) {
    app->type = fn_type;
    return fn_ref;
  }

  Type *env_type = app->type->closure_meta;
  if (!env_type || env_type->kind != T_CONS ||
      env_type->data.T_CONS.num_args < 1) {
    return MIR_NO_VALUE;
  }
  MirValueId synth_value =
      mir_fn_ref(builder, env_type->data.T_CONS.args[0], app, synth->ctor_fn);
  MirValueIdVec fields = {0};
  mir_value_id_vec_push(arena, &fields, synth_value);
  MirValueId env = mir_emit_construct_items(
      builder, MIR_CONSTRUCT_CLOSURE_ENV, app->type->closure_meta, app, fields);
  return mir_emit_closure(builder, app->type, app, fn_ref, env, fn);
}

static MirValueId audio_mir_array_num_at(MirBuilder *builder, Ast *origin,
                                         MirValueId array, Type *array_type,
                                         MirArena *arena, int index) {
  if (!builder || !origin || array == MIR_NO_VALUE || !array_type || !arena ||
      !is_array_type(array_type)) {
    return MIR_NO_VALUE;
  }

  Type *element_type = audio_mir_array_element_type(array_type);
  Type *ptr_type = audio_mir_ptr_to(arena, element_type);
  if (!element_type || !ptr_type) {
    return MIR_NO_VALUE;
  }

  MirValueId offset = mir_tuple_get(builder, &t_int, origin, array, 1);
  MirValueId data = mir_tuple_get(builder, ptr_type, origin, array, 2);
  MirValueId position = mir_iadd(builder, &t_int, origin, offset,
                                 mir_const_int(builder, &t_int, origin, index));
  MirValueId element_ptr =
      mir_ptr_offset(builder, ptr_type, origin, data, position);
  return mir_ptr_load(builder, element_type, origin, element_ptr);
}

static MirValueId MirCompileSynthHandler(MirBuilder *builder, Ast *app,
                                         MirCtx *ctx,
                                         MirBuiltinSymbol *symbol) {
  /* shortcut: array length must match synth arity, validate before calling. */
  (void)symbol;
  if (!builder || !builder->program || !app || app->tag != AST_APPLICATION ||
      app->data.AST_APPLICATION.len != 2) {
    return MIR_NO_VALUE;
  }

  Ast *args = app->data.AST_APPLICATION.args;
  MirAudioSynthSymbol *synth =
      audio_mir_resolve_synth_symbol_arg(builder, args, ctx);
  MirArena *arena = audio_mir_bundle_arena(builder);
  if (!synth || !synth->ctor_fn || !arena || !args[1].type ||
      !is_array_type(args[1].type) ||
      audio_mir_array_element_type(args[1].type) != &t_num) {
    return MIR_NO_VALUE;
  }

  MirValueId array = mir_expr(builder, args + 1, ctx);
  if (array == MIR_NO_VALUE) {
    return MIR_NO_VALUE;
  }

  int count = synth->metadata.count;
  MirValueId values[count ? count : 1];
  for (int i = 0; i < count; i++) {
    values[i] =
        audio_mir_array_num_at(builder, app, array, args[1].type, arena, i);
    if (values[i] == MIR_NO_VALUE) {
      return MIR_NO_VALUE;
    }
  }

  MirValueId ctor =
      mir_fn_ref(builder, synth->ctor_fn->type, app, synth->ctor_fn);
  app->type = &t_ptr;
  return mir_call_value(builder, &t_ptr, app, ctor, synth->ctor_fn->type,
                        values, (size_t)count);
}

static MirValueId MirCompileDefaultHandler(MirBuilder *builder, Ast *app,
                                           MirCtx *ctx,
                                           MirBuiltinSymbol *symbol) {
  (void)symbol;
  if (!builder || !builder->program || !app || app->tag != AST_APPLICATION ||
      app->data.AST_APPLICATION.len != 2) {
    return MIR_NO_VALUE;
  }

  Ast *args = app->data.AST_APPLICATION.args;
  MirAudioSynthSymbol *synth =
      audio_mir_resolve_synth_symbol_arg(builder, args + 1, ctx);
  MirArena *arena = audio_mir_bundle_arena(builder);
  /* shortcut: defaults length must match synth arity; caller supplies it. */
  if (!synth || !synth->ctor_fn || !arena || !app->type ||
      !is_closure(app->type) || !app->type->closure_meta) {
    return MIR_NO_VALUE;
  }

  Type *plist_type = app->type->data.T_FN.from;
  Type *pair_type = type_of_list(plist_type);
  Type *ref_type = pair_type->data.T_CONS.args[1];
  Type *option = create_option_type(&t_num);
  Type *array_type = create_array_type(&t_num);
  Type *callable_params[] = {plist_type};
  Type *callable_type = audio_mir_fn_type(arena, callable_params, 1, &t_ptr);
  Type *fn_type = audio_mir_fn_type(arena, NULL, 0, callable_type);

  fn_type->data.T_FN.from = app->type->closure_meta;

  static unsigned default_node_counter = 0;
  char *fn_name =
      mir_arena_printf(arena, "__ylc_default_node_%u", default_node_counter++);
  MirFunction *fn = mir_program_add_function_arena(builder->program, fn_name,
                                                   fn_type, app, arena);
  MirBlock *entry = fn ? mir_function_add_block(fn, "entry") : NULL;
  MirBlock *cond = fn ? mir_function_add_block(fn, "cond") : NULL;
  MirBlock *body = fn ? mir_function_add_block(fn, "body") : NULL;
  MirBlock *repeat = fn ? mir_function_add_block(fn, "repeat") : NULL;
  MirBlock *after = fn ? mir_function_add_block(fn, "after") : NULL;

  MirValueId env =
      mir_function_add_param(fn, "$env", app->type->closure_meta, app);
  MirValueId plist = mir_function_add_param(fn, "plist", plist_type, app);

  MirBuilder wb;
  mir_builder_init(&wb, builder->program, fn);
  mir_builder_position_at_end(&wb, entry);
  // Process older bindings first so the newest entry wins.
  plist = mir_emit_op1(&wb, MIR_OP_KIND_LIST_REVERSE, plist_type, app, plist);
  MirValueId initial_values = mir_tuple_get(&wb, array_type, app, env, 0);
  MirValueId defaults[synth->metadata.count ? synth->metadata.count : 1];
  for (int i = 0; i < synth->metadata.count; i++) {
    defaults[i] =
        audio_mir_array_num_at(&wb, app, initial_values, array_type, arena, i);
  }
  mir_builder_set_br(&wb, cond->id);

  /* Carry per-call arguments through the loop; captured defaults stay
   * read-only. */
  mir_builder_position_at_end(&wb, cond);
  MirPhiIncomingVec plist_incoming = {0};
  mir_phi_incoming_vec_push(
      arena, &plist_incoming,
      (MirPhiIncoming){.block = entry->id, .value = plist});
  MirValueId current_plist = mir_phi(&wb, plist_type, app, plist_incoming);
  for (int i = 0; i < synth->metadata.count; i++) {
    MirPhiIncomingVec incoming = {0};
    mir_phi_incoming_vec_push(
        arena, &incoming,
        (MirPhiIncoming){.block = entry->id, .value = defaults[i]});
    defaults[i] = mir_phi(&wb, &t_num, app, incoming);
  }
  MirValueId empty_test = mir_list_is_empty(&wb, app, current_plist);
  mir_builder_set_cond(&wb, empty_test, after->id, body->id);

  mir_builder_position_at_end(&wb, after);
  MirValueId ctor = mir_fn_ref(&wb, synth->ctor_fn->type, app, synth->ctor_fn);
  MirValueId result =
      mir_call_value(&wb, &t_ptr, app, ctor, synth->ctor_fn->type, defaults,
                     (size_t)synth->metadata.count);
  mir_builder_set_return(&wb, result);

  mir_builder_position_at_end(&wb, body);
  MirValueId head = mir_list_head(&wb, pair_type, app, current_plist);
  MirValueId tail = mir_list_tail(&wb, plist_type, app, current_plist);
  MirValueId name = mir_tuple_get(&wb, &t_string, app, head, 0);
  MirValueId ref = mir_tuple_get(&wb, ref_type, app, head, 1);

  Type *lookup_params[] = {&t_ptr, &t_int, &t_string};
  Type *lookup_type = audio_mir_fn_type(arena, lookup_params, 3, &t_int);
  MirValueId lookup =
      audio_mir_extern_ref(&wb, "ylc_pmap_lookup", lookup_type, app);
  MirValueId table = audio_name_table(
      &wb, app, NULL, synth->metadata.param_names, NULL, synth->metadata.count);
  MirValueId index = mir_call_value(
      &wb, &t_int, app, lookup, lookup_type,
      (MirValueId[]){table,
                     mir_const_int(&wb, &t_int, app, synth->metadata.count),
                     name},
      3);
  for (int i = 0; i < synth->metadata.count; i++) {
    MirBlock *previous = wb.block;
    MirBlock *read = mir_function_add_block(fn, "read");
    MirBlock *set = mir_function_add_block(fn, "set");
    MirBlock *next = mir_function_add_block(fn, "next");
    if (!read || !set || !next) {
      return MIR_NO_VALUE;
    }
    MirValueId matches =
        mir_ieq(&wb, app, index, mir_const_int(&wb, &t_int, app, i));
    mir_builder_set_cond(&wb, matches, read->id, next->id);

    mir_builder_position_at_end(&wb, read);
    MirValueId result =
        mir_emit_op1(&wb, MIR_OP_KIND_FROM_DYNAMIC, option, app, ref);
    MirValueId tag = mir_variant_tag(&wb, app, result);
    MirValueId valid = mir_tag_eq(&wb, app, tag, 0, TYPE_NAME_SOME);
    MirValueId fallback = audio_mir_array_num_at(
        &wb, app, initial_values, array_type, arena, i);
    mir_builder_set_cond(&wb, valid, set->id, next->id);

    mir_builder_position_at_end(&wb, set);
    MirValueId payload = mir_variant_payload(
        &wb, app, result, option->data.T_CONS.args[0], 0, TYPE_NAME_SOME);
    MirValueId value = mir_tuple_get(&wb, &t_num, app, payload, 0);
    mir_builder_set_br(&wb, next->id);

    mir_builder_position_at_end(&wb, next);
    MirPhiIncomingVec incoming = {0};
    mir_phi_incoming_vec_push(
        arena, &incoming,
        (MirPhiIncoming){.block = previous->id, .value = defaults[i]});
    mir_phi_incoming_vec_push(
        arena, &incoming,
        (MirPhiIncoming){.block = read->id, .value = fallback});
    mir_phi_incoming_vec_push(
        arena, &incoming, (MirPhiIncoming){.block = set->id, .value = value});
    MirValueId selected = mir_phi(&wb, &t_num, app, incoming);
    MirInstr *param_phi = mir_function_find_def_instr(fn, defaults[i]);
    if (!param_phi) {
      return MIR_NO_VALUE;
    }
    mir_phi_incoming_vec_push(
        arena, &param_phi->data.phi.incoming,
        (MirPhiIncoming){.block = repeat->id, .value = selected});
  }
  mir_builder_set_br(&wb, repeat->id);

  mir_builder_position_at_end(&wb, repeat);
  mir_builder_set_br(&wb, cond->id);
  MirInstr *plist_phi = mir_function_find_def_instr(fn, current_plist);

  if (!plist_phi) {
    return MIR_NO_VALUE;
  }
  mir_phi_incoming_vec_push(
      arena, &plist_phi->data.phi.incoming,
      (MirPhiIncoming){.block = repeat->id, .value = tail});

  MirValueId defaults_value = mir_expr(builder, args, ctx);
  if (defaults_value == MIR_NO_VALUE) {
    return MIR_NO_VALUE;
  }
  MirValueIdVec fields = {0};
  mir_value_id_vec_push(arena, &fields, defaults_value);
  for (int i = 1; i < app->type->closure_meta->data.T_CONS.num_args; i++) {
    Type *field_type = app->type->closure_meta->data.T_CONS.args[i];
    mir_value_id_vec_push(arena, &fields,
                          mir_fn_ref(builder, field_type, app, synth->ctor_fn));
  }
  MirValueId env_value = mir_emit_construct_items(
      builder, MIR_CONSTRUCT_CLOSURE_ENV, app->type->closure_meta, app, fields);
  MirValueId fn_ref = mir_fn_ref(builder, fn_type, app, fn);
  return mir_emit_closure(builder, app->type, app, fn_ref, env_value, fn);
}

static void audio_jit_init_wavetables(void) {
  static bool initialized = false;
  if (initialized) {
    return;
  }
  // maketable_sin();
  initialized = true;
}

static const char *audio_kernel_path;

static void audio_jit_register_osc_kernel_bitcode(const char *bitcode_path) {
  const char *path = bitcode_path && bitcode_path[0] != '\0'
                         ? bitcode_path
                         : audio_kernel_path;

  // Every independent compilation owns its kernel definitions.
  if (ylc_mir_program && !mir_program_add_llvm_bitcode(ylc_mir_program, path)) {
    fprintf(stderr, "audio_jit: failed to register LLVM bitcode '%s'\n", path);
  }

  if (ylc_jit_module && !ylc_link_llvm_bitcode_file(ylc_jit_module, path)) {
    fprintf(stderr, "audio_jit: failed to link LLVM bitcode '%s'\n", path);
  }
}

static void audio_mir_register_node_builtin(TypeEnv *tenv) {
  if (!audio_mir_osc_node_ctor_name(tenv ? tenv->name : NULL)) {
    return;
  }

  mir_register_builtin(ylc_mir_program, tenv, MirCompileAudioNodeBuiltinHandler,
                       MIR_BUILTIN_SYMBOL_EXTENSION,
                       (MirOperandUse[]){MIR_OPERAND_USE_BORROW}, 1,
                       MIR_RESULT_OWNED);
}

static MirFunction *mir_build_standalone_play_pattern_step(MirBuilder *builder,
                                                           Ast *app,
                                                           Type *coro_type) {
  if (!builder || !builder->fn || !is_coroutine_type(coro_type) ||
      !coro_type->data.T_CONS.args || coro_type->data.T_CONS.num_args < 1) {
    return NULL;
  }

  MirArena *step_arena = audio_mir_bundle_arena(builder);
  if (step_arena == builder->program->durable_arena) {
    coro_type = deep_copy_type(coro_type);
  }

  Type *yield_type = coro_type->data.T_CONS.args[0];
  Type *next_type = create_option_type(yield_type);
  Type *some_type = next_type && next_type->data.T_CONS.args
                        ? next_type->data.T_CONS.args[0]
                        : NULL;
  if (!yield_type || !next_type || !some_type) {
    return NULL;
  }

  Type *step_params[] = {coro_type, &t_uint64};
  Type *step_type =
      audio_mir_fn_type(step_arena, step_params,
                        sizeof(step_params) / sizeof(step_params[0]), &t_void);
  if (!step_type) {
    return NULL;
  }

  static unsigned play_pattern_step_counter = 0;
  char step_name[80];
  snprintf(step_name, sizeof(step_name), "__ylc_play_pattern_step_%u",
           play_pattern_step_counter++);

  MirFunction *step = mir_program_add_function_arena(
      builder->program, step_name, step_type, app, step_arena);
  if (!step) {
    return NULL;
  }

  MirValueId handle = mir_function_add_param(step, "handle", coro_type, app);
  MirValueId tick = mir_function_add_param(step, "tick", &t_uint64, app);
  if (handle == MIR_NO_VALUE || tick == MIR_NO_VALUE) {
    return NULL;
  }

  MirBlock *entry = mir_function_add_block(step, "entry");
  MirBlock *resume_block = mir_function_add_block(step, "coro.resume");
  MirBlock *value_block = mir_function_add_block(step, "coro.value");
  MirBlock *finished = mir_function_add_block(step, "coro.finished");
  if (!entry || !resume_block || !value_block || !finished) {
    return NULL;
  }

  MirBuilder wb;
  mir_builder_init(&wb, builder->program, step);

  mir_builder_position_at_end(&wb, entry);
  mir_builder_set_br(&wb, resume_block->id);

  mir_builder_position_at_end(&wb, resume_block);
  MirValueId next = mir_coro_next(&wb, app, handle, coro_type);
  MirValueId tag = mir_variant_tag(&wb, app, next);
  MirValueId is_some = mir_tag_eq(&wb, app, tag, 0, TYPE_NAME_SOME);
  if (next == MIR_NO_VALUE || tag == MIR_NO_VALUE || is_some == MIR_NO_VALUE) {
    return NULL;
  }
  mir_builder_set_cond(&wb, is_some, value_block->id, finished->id);

  mir_builder_position_at_end(&wb, value_block);
  MirValueId payload =
      mir_variant_payload(&wb, app, next, some_type, 0, TYPE_NAME_SOME);
  MirValueId yielded = mir_tuple_get(&wb, yield_type, app, payload, 0);
  MirValueId dur = is_tuple_type(yield_type)
                       ? mir_tuple_get(&wb, yield_type, app, yielded, 0)
                       : yielded;
  if (payload == MIR_NO_VALUE || yielded == MIR_NO_VALUE ||
      dur == MIR_NO_VALUE) {
    return NULL;
  }

  Type *sched_params[] = {&t_uint64, &t_num};
  Type *schedule_event_type =
      audio_mir_fn_type(wb.fn->arena, sched_params,
                        sizeof(sched_params) / sizeof(sched_params[0]), &t_ptr);
  MirValueId schedule_event_fn = audio_mir_extern_ref(
      &wb, "ylc_schedule_current_task_event", schedule_event_type, app);
  if (schedule_event_fn == MIR_NO_VALUE) {
    return NULL;
  }

  MirValueId sched_args[] = {tick, dur};
  mir_call_value(&wb, &t_ptr, app, schedule_event_fn, schedule_event_type,
                 sched_args, sizeof(sched_args) / sizeof(sched_args[0]));
  mir_builder_set_return(&wb, mir_const_void(&wb, &t_void, app));

  mir_builder_position_at_end(&wb, finished);
  Type *complete_type = audio_mir_fn_type(wb.fn->arena, NULL, 0, &t_void);
  MirValueId complete_fn = audio_mir_extern_ref(
      &wb, "ylc_complete_current_task", complete_type, app);
  if (complete_fn != MIR_NO_VALUE) {
    mir_call_value(&wb, &t_void, app, complete_fn, complete_type, NULL, 0);
  }
  mir_builder_set_return(&wb, mir_const_void(&wb, &t_void, app));

  return step;
}

static MirValueId MirStandalonePlayPatternHandler(MirBuilder *builder, Ast *app,
                                                  MirCtx *ctx,
                                                  MirBuiltinSymbol *symbol) {
  (void)symbol;
  if (!builder || !app || app->tag != AST_APPLICATION ||
      app->data.AST_APPLICATION.len < 2) {
    return MIR_NO_VALUE;
  }

  Ast *quant_ast = app->data.AST_APPLICATION.args;
  Ast *coro_ast = app->data.AST_APPLICATION.args + 1;
  MirValueId quant = mir_expr(builder, quant_ast, ctx);
  MirValueId cor = mir_expr(builder, coro_ast, ctx);
  if (quant == MIR_NO_VALUE || cor == MIR_NO_VALUE) {
    return MIR_NO_VALUE;
  }

  Type *coro_type = mir_function_value_type(builder->fn, cor);
  if (!is_coroutine_type(coro_type)) {
    coro_type = is_coroutine_type(coro_ast->type) ? coro_ast->type : app->type;
  }
  if (!is_coroutine_type(coro_type)) {
    return MIR_NO_VALUE;
  }

  MirFunction *step =
      mir_build_standalone_play_pattern_step(builder, app, coro_type);
  if (!step) {
    return MIR_NO_VALUE;
  }

  MirArena *start_arena = audio_mir_bundle_arena(builder);
  Type *start_coro_type = start_arena == builder->program->durable_arena
                              ? deep_copy_type(coro_type)
                              : coro_type;
  Type *start_params[] = {&t_num, &t_ptr, start_coro_type};
  Type *start_type =
      audio_mir_fn_type(start_arena, start_params,
                        sizeof(start_params) / sizeof(start_params[0]), &t_ptr);
  MirFunction *start_extern =
      audio_mir_extern_fn(builder, "ylc_play_pattern_start", start_type, app);
  if (start_extern && start_extern->summary.param_uses.len >= 3) {
    start_extern->summary.param_uses.items[2] = MIR_OPERAND_USE_CONSUME;
  }
  MirValueId start_fn = start_extern
                            ? mir_fn_ref(builder, start_type, app, start_extern)
                            : MIR_NO_VALUE;
  MirValueId step_ref = mir_fn_ref(builder, step->type, app, step);
  if (start_fn == MIR_NO_VALUE || step_ref == MIR_NO_VALUE) {
    return MIR_NO_VALUE;
  }

  MirValueId start_args[] = {quant, step_ref, cor};
  return mir_call_value(builder, &t_ptr, app, start_fn, start_type, start_args,
                        sizeof(start_args) / sizeof(start_args[0]));
}

/* Library-load constructor: runs when `libaudio_jit.so` is loaded (the engine
   dependency). This wires the audio JIT into the MIR/JIT before any user code
   is compiled:
     1. Register the precompiled kernel bitcode (`osc_kernels.bc`) so C kernel
        symbols (e.g. `ylc_audio_sin_osc_kernel`) can be linked by the JIT.
     2. Register per-environment "node" builtins (the `@Audio`-typed node
        constructor builtins) and the top-level `Audio` builtin handler
        (`MirCompileAudioHandler`) that drives `@Audio fn` synth construction.
   The audio thread is already running by this point (the engine stream starts
   on engine init); user `@Audio fn`s compile later into synth bundles that the
   engine then drives per sample. */
void ylc_audio_jit_register_current_program(const char *osc_bitcode_path) {
  // audio_jit_init_wavetables();
  audio_jit_register_osc_kernel_bitcode(osc_bitcode_path);

  if (!ylc_mir_program || !ylc_mir_ctx) {
    return;
  }

  // Decoded modules have no source environment; names bind through this table.
  for (size_t i = 0; i < sizeof(audio_builtins) / sizeof(*audio_builtins);
       i++) {
    TypeEnv tenv = {.name = audio_builtins[i].name};
    audio_mir_register_node_builtin(&tenv);
  }
  for (TypeEnv *tenv = ylc_mir_ctx->env; tenv; tenv = tenv->next) {
    audio_mir_register_node_builtin(tenv);
  }

  TypeEnv audio_tenv = {.name = "Audio"};
  mir_register_builtin(ylc_mir_program, &audio_tenv, MirCompileAudioHandler,
                       MIR_BUILTIN_SYMBOL_EXTENSION, NULL, 0, MIR_RESULT_NONE);

  TypeEnv play_tenv = {.name = "play_pattern"};
  mir_register_builtin(ylc_mir_program, &play_tenv,
                       MirStandalonePlayPatternHandler,
                       MIR_BUILTIN_SYMBOL_EXTENSION, NULL, 0, MIR_RESULT_OWNED);

  TypeEnv pmap_tenv = {.name = "pmap"};
  mir_register_builtin(ylc_mir_program, &pmap_tenv, MirCompilePmapHandler,
                       MIR_BUILTIN_SYMBOL_EXTENSION, NULL, 0, MIR_RESULT_NONE);

  TypeEnv synth_tenv = {.name = "synth"};
  mir_register_builtin(ylc_mir_program, &synth_tenv, MirCompileSynthHandler,
                       MIR_BUILTIN_SYMBOL_EXTENSION, NULL, 0, MIR_RESULT_NONE);

  TypeEnv default_tenv = {.name = "synth_default"};
  mir_register_builtin(ylc_mir_program, &default_tenv, MirCompileDefaultHandler,
                       MIR_BUILTIN_SYMBOL_EXTENSION, NULL, 0, MIR_RESULT_NONE);
}

static void ylc_audio_jit_register_program(MirProgram *program, MirCtx *ctx) {
  MirProgram *saved_program = ylc_mir_program;
  MirCtx *saved_ctx = ylc_mir_ctx;

  ylc_mir_program = program;
  ylc_mir_ctx = ctx;
  ylc_audio_jit_register_current_program(NULL);

  ylc_mir_program = saved_program;
  ylc_mir_ctx = saved_ctx;
}

// The descriptor carries layouts and code references, never process state or
// ASTs.
enum {
  AUDIO_CODEC_VERSION = 2,
  AUDIO_CODEC_HEADER = 4,
  AUDIO_CODEC_PARAM_WORDS = 3,
  AUDIO_CODEC_MAX_PARAMS = 4096,
  AUDIO_CODEC_MAX_STATE = 64 * 1024 * 1024,
};

static bool audio_cache_pack(const MirSymbol *symbol, MirArena *arena,
                             MirExtPayload *out) {
  if (!symbol || symbol->kind != MIR_SYMBOL_CUSTOM ||
      symbol->as.custom.handler != MirAudioSynthSymbolHandler) {
    return false;
  }
  const MirAudioSynthSymbol *s = symbol->as.custom.data;
  if (!s || s->scope != AUDIO_SYNTH_EXPORTED || s->capture_count ||
      s->num_inputs < 0 || s->num_inputs > AUDIO_CODEC_MAX_PARAMS ||
      s->metadata.count != s->num_inputs || !s->name || !s->ctor_fn ||
      !s->init_fn || !s->kernel_fn || !s->frame_fn || !s->block_fn) {
    return false;
  }
  *out = (MirExtPayload){.word_count = AUDIO_CODEC_HEADER +
                                       AUDIO_CODEC_PARAM_WORDS * s->num_inputs,
                         .string_count = 1 + s->num_inputs,
                         .function_count = AUDIO_BUNDLE_FUNCTIONS};
  out->words = mir_arena_alloc(arena, out->word_count * sizeof(*out->words),
                               __alignof__(uint32_t));
  out->strings = mir_arena_alloc(
      arena, out->string_count * sizeof(*out->strings), __alignof__(char *));
  out->functions =
      mir_arena_alloc(arena, out->function_count * sizeof(*out->functions),
                      __alignof__(MirFunction *));
  if (!out->words || !out->strings || !out->functions) {
    return false;
  }
  out->words[0] = s->num_inputs;
  out->words[1] = s->signal_count;
  out->words[2] = s->output_lanes;
  out->words[3] = s->state_bytes;
  out->strings[0] = s->name;
  for (int i = 0; i < s->num_inputs; i++) {
    size_t base = AUDIO_CODEC_HEADER + AUDIO_CODEC_PARAM_WORDS * i;
    if (!s->params || !s->param_names || !s->param_names[i] ||
        s->params[i].state_offset > UINT32_MAX) {
      return false;
    }
    out->words[base] = s->params[i].kind;
    out->words[base + 1] = s->params[i].input_index;
    out->words[base + 2] = s->params[i].state_offset;
    out->strings[i + 1] = s->param_names[i];
  }
  out->functions[0] = s->ctor_fn;
  out->functions[1] = s->init_fn;
  out->functions[2] = s->kernel_fn;
  out->functions[3] = s->frame_fn;
  out->functions[4] = s->block_fn;
  return true;
}

static bool audio_cache_signatures(const MirExtPayload *in, unsigned count,
                                   unsigned lanes) {
  const size_t arities[] = {count, 1, count + 4, 5, 6};
  for (size_t i = 0; i < AUDIO_BUNDLE_FUNCTIONS; i++) {
    MirFunction *fn = in->functions[i];
    if (!fn || fn->is_extern || !fn->type || fn->params.len != arities[i]) {
      return false;
    }
    for (size_t j = 0; j < i; j++) {
      if (in->functions[j] == fn) {
        return false;
      }
    }
  }
  MirFunction *ctor = in->functions[0];
  MirFunction *init = in->functions[1];
  MirFunction *kernel = in->functions[2];
  MirFunction *frame = in->functions[3];
  MirFunction *block = in->functions[4];
  if (!audio_mir_is_ptr_type(fn_return_type(ctor->type)) ||
      fn_return_type(init->type)->kind != T_VOID ||
      fn_return_type(frame->type)->kind != T_VOID ||
      fn_return_type(block->type)->kind != T_VOID ||
      audio_mir_kernel_output_lanes(kernel) != (int)lanes ||
      !audio_mir_is_ptr_type(init->params.items[0].type)) {
    return false;
  }
  for (size_t i = 0; i < 2; i++) {
    if (!audio_mir_is_ptr_type(kernel->params.items[i].type) ||
        !audio_mir_is_ptr_type(frame->params.items[i].type) ||
        !audio_mir_is_ptr_type(block->params.items[i].type)) {
      return false;
    }
  }
  return kernel->params.items[2].type->kind == T_INT &&
         kernel->params.items[3].type->kind == T_NUM &&
         audio_mir_is_ptr_type(frame->params.items[2].type) &&
         frame->params.items[3].type->kind == T_INT &&
         frame->params.items[4].type->kind == T_NUM &&
         audio_mir_is_ptr_type(block->params.items[2].type) &&
         block->params.items[3].type->kind == T_INT &&
         block->params.items[4].type->kind == T_INT &&
         block->params.items[5].type->kind == T_NUM;
}

static bool audio_cache_unpack(const MirExtPayload *in, MirArena *arena,
                               MirSymbol *symbol) {
  if (in->word_count < AUDIO_CODEC_HEADER ||
      in->function_count != AUDIO_BUNDLE_FUNCTIONS) {
    return false;
  }
  unsigned count = in->words[0];
  unsigned signals = in->words[1];
  unsigned lanes = in->words[2];
  unsigned bytes = in->words[3];
  if (count > AUDIO_CODEC_MAX_PARAMS || signals > count || !lanes ||
      lanes > AUDIO_CODEC_MAX_PARAMS || bytes > AUDIO_CODEC_MAX_STATE ||
      in->word_count != AUDIO_CODEC_HEADER + AUDIO_CODEC_PARAM_WORDS * count ||
      in->string_count != count + 1) {
    return false;
  }
  for (size_t i = 0; i < in->string_count; i++) {
    if (!in->strings[i]) {
      return false;
    }
  }
  if (!audio_cache_signatures(in, count, lanes)) {
    return false;
  }
  MirAudioSynthSymbol *s = mir_arena_alloc(arena, sizeof(*s), __alignof__(*s));
  AudioParam *params = mir_arena_alloc(
      arena, (count ? count : 1) * sizeof(*params), __alignof__(*params));
  if (!s || !params) {
    return false;
  }
  unsigned next_signal = 0;
  for (unsigned i = 0; i < count; i++) {
    size_t base = AUDIO_CODEC_HEADER + AUDIO_CODEC_PARAM_WORDS * i;
    unsigned kind = in->words[base];
    unsigned index = in->words[base + 1];
    unsigned offset = in->words[base + 2];
    if (kind > AUDIO_PARAM_BUFFER || offset > bytes ||
        (kind == AUDIO_PARAM_SIGNAL && index != next_signal++) ||
        (kind == AUDIO_PARAM_BUFFER &&
         (bytes - offset < sizeof(void *) || offset % __alignof__(void *)))) {
      return false;
    }
    params[i] = (AudioParam){
        .kind = kind, .input_index = (int)index, .state_offset = offset};
  }
  if (next_signal != signals) {
    return false;
  }
  *s = (MirAudioSynthSymbol){.name = in->strings[0],
                             .scope = AUDIO_SYNTH_EXPORTED,
                             .metadata = {.id = next_synth_metadata_id++,
                                          .param_names = in->strings + 1,
                                          .count = count},
                             .num_inputs = count,
                             .signal_count = signals,
                             .output_lanes = lanes,
                             .params = params,
                             .param_names = in->strings + 1,
                             .state_bytes = bytes,
                             .ctor_fn = in->functions[0],
                             .init_fn = in->functions[1],
                             .kernel_fn = in->functions[2],
                             .frame_fn = in->functions[3],
                             .block_fn = in->functions[4]};
  symbol->kind = MIR_SYMBOL_CUSTOM;
  symbol->as.custom.handler = MirAudioSynthSymbolHandler;
  symbol->as.custom.data = s;
  return true;
}

static bool audio_cache_builtin(const MirBuiltinSymbol *symbol) {
  if (!symbol || symbol->kind != MIR_BUILTIN_SYMBOL_EXTENSION || symbol->data) {
    return false;
  }
  return symbol->handler == MirCompileAudioHandler ||
         symbol->handler == MirCompileAudioNodeBuiltinHandler ||
         symbol->handler == MirStandalonePlayPatternHandler ||
         symbol->handler == MirCompilePmapHandler ||
         symbol->handler == MirCompileSynthHandler ||
         symbol->handler == MirCompileDefaultHandler;
}

typedef struct {
  const char *path;
  struct stat loaded;
} AudioCacheImage;
static AudioCacheImage audio_cache_images[2];

static bool audio_cache_ready(void) {
  for (size_t i = 0;
       i < sizeof(audio_cache_images) / sizeof(*audio_cache_images); i++) {
    AudioCacheImage *image = &audio_cache_images[i];
    struct stat current;
    if (!image->path || stat(image->path, &current) ||
        current.st_dev != image->loaded.st_dev ||
        current.st_ino != image->loaded.st_ino ||
        current.st_size != image->loaded.st_size ||
        current.st_ctime != image->loaded.st_ctime) {
      return false;
    }
#ifdef __APPLE__
    if (current.st_ctimespec.tv_nsec != image->loaded.st_ctimespec.tv_nsec) {
      return false;
    }
#else
    if (current.st_ctim.tv_nsec != image->loaded.st_ctim.tv_nsec) {
      return false;
    }
#endif
  }
  return true;
}

// Keep the kernel paired with the loaded plugin, even outside the project.
static const char *find_audio_kernel(const char *plugin) {
  static const char relative[] = "build/osc_kernels.bc";
  const char *slash = plugin ? strrchr(plugin, '/') : NULL;
  char *path = NULL;
  struct stat info;
  if (slash && asprintf(&path, "%.*s/%s", (int)(slash - plugin), plugin,
                        relative) >= 0) {
    if (stat(path, &info) == 0) {
      return path;
    }
    free(path);
  }

  const char *base = ylc_config.base_libs_dir;
  if (base && asprintf(&path, "%s/libs/audio_jit/%s", base, relative) >= 0) {
    return path;
  }
  return "libs/audio_jit/build/osc_kernels.bc";
}

static void audio_cache_record(void) {
  const void *addresses[] = {(const void *)audio_cache_pack,
                             (const void *)get_audio_ctx};
  for (size_t i = 0; i < sizeof(addresses) / sizeof(*addresses); i++) {
    Dl_info info;
    if (dladdr(addresses[i], &info) && info.dli_fname) {
      audio_cache_images[i].path = realpath(info.dli_fname, NULL);
      if (audio_cache_images[i].path) {
        stat(audio_cache_images[i].path, &audio_cache_images[i].loaded);
      }
    }
  }
}

// Audio owns its supported layout and every resource that affects generated
// code.
static const char *const *audio_cache_resources(const char *library,
                                                size_t *count) {
  static const char *paths[3];
  if (!audio_cache_images[0].path || strcmp(library, audio_cache_images[0].path)) {
    return NULL;
  }
  paths[0] = audio_cache_images[0].path;
  paths[1] = audio_cache_images[1].path;
  paths[2] = audio_kernel_path;
  *count = sizeof(paths) / sizeof(*paths);
  return paths;
}

static const MirExtProvider audio_cache_provider = {
    .name = "audio_jit",
    .version = AUDIO_CODEC_VERSION,
    .ready = audio_cache_ready,
    .pack = audio_cache_pack,
    .unpack = audio_cache_unpack,
    .builtin = audio_cache_builtin,
    .resources = audio_cache_resources};

__attribute__((constructor)) static void ylc_audio_jit_init(void) {
  audio_cache_record();
  audio_kernel_path = find_audio_kernel(audio_cache_images[0].path);
  mir_ext_register(&audio_cache_provider);
  ylc_register_mir_program_init(ylc_audio_jit_register_program);
  ylc_audio_jit_register_current_program(NULL);
}
#endif
