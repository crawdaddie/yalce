# Audio module cache integration

Goal: reuse imported synth libraries as typed MIR plus native objects in scripts
and the REPL. Keep the existing object format, linker and session lifetimes.
Prompt-generated synths/specializations remain in memory; module-owned generated
functions belong to their module artifact.

Audio and GUI libraries can enter interactive mode after script execution starts.
Their cached code and bindings must use the persistent session JIT even when the
command omitted `-i`. A temporary script JIT cannot own live callbacks.

## Implemented

- Capture-free synth descriptors and typed MIR share the existing `.o` bundles.
- Inline namespaces, custom operator names and reusable concrete specializations
  survive restoration. `DSP_common`, `DSP` and `Timezone` pass warm-import tests.
- Declared audio plugin loads restore compiler handlers before decoding. Plugin,
  engine and kernel-bitcode fingerprints participate in bundle keys.
- Scripts and prompts use the persistent session JIT. Nodes created before a
  script enters interactive mode retain their code.
- Headless tests cover mono/stereo rendering, independent state, caller synth
  composition, parameter maps/defaults and once-only initialization. The real
  DSP/Timezone tests interpose device startup; they do not open audio hardware.

Unknown plugins and captured synth export descriptors still fall back to source.
Live audio-thread shutdown and broader resource-synth coverage remain separate
acceptance work. Source-path buffer/capture regressions pass; that alone does not
establish cached buffer/capture support.

## Integration boundary

`libs/audio_jit/audio_jit.c` already emits ordinary MIR functions: constructor,
state initializer, kernel and frame adapter. Their native objects need no separate
audio cache format. Existing native partitioning is the starting point.

The portable interface represents `MirAudioSynthSymbol`: parameter names/kinds,
signal indices, state offsets/size, output lanes, four function references and
capture eligibility. It is exported as `MIR_SYMBOL_CUSTOM` with a handler/data
pointer. A versioned provider codec restores that pointer locally; captures are
rejected rather than serializing their ASTs.

`ylc_audio_jit_init` registers per-program compiler hooks; those register Audio,
node constructors, pmap, synth and synth_default handlers. Kernel implementations
come from `osc_kernels.bc`, linked before LLVM optimization. Its registration
previously used a process-static REPL flag. Registration now follows each MIR
program, and linked kernel definitions retain private linkage in each LLVM unit.

`DSP.ylc` loads the plugin and separately calls `init_audio`. Compiler registration
must run on cache hits; opening audio devices must remain a runtime initializer
effect. Use `test/fixtures/audio_jit/DSP_noinit.ylc` for the first gate. The source
header's claim that library loading already starts audio is not a loader contract:
the engine constructor is commented out and DSP explicitly calls `init_audio`.

## Serial implementation tasks

### 1. Establish an object-reuse baseline

- Add a small imported synth module using the no-device fixture: one mono synth,
  a stereo synth and a parent synth calling the mono synth.
- Audit its actual emitted MIR operations, type metadata, native relocations and
  undefined symbols. Identify unsupported codec fields from evidence.
- Reuse one emitted owner object with two callers in fresh processes; construct
  fresh nodes and render through the existing headless test harness.
- Count synth MIR construction, LLVM optimization and owner object emission.

Gate: unchanged samples and independent node state using reused native code.
Do not treat the existing whole-script Audio cache test as a module-cache hit.

### 2. Restore explicit plugin dependencies

- Add a bounded plugin dependency record for the known audio plugin: resolved
  library path, plugin/codec ABI version, engine dependency and kernel bitcode.
- Bootstrap compiler registration before interface decoding and final key
  calculation. Rebind handlers by provider/name, never stored addresses.
- Extend the current dlopen bypass only for supported, declared plugin loads;
  arbitrary plugin effects still use source fallback.
- Separate process library loading, per-MIR-program registration and per-JIT
  symbol installation. Make registration idempotent and transaction-aware.
- Fingerprint plugin, engine and bitcode revisions explicitly. A `.bc` edit must
  invalidate affected objects even if the loaded shared library is unchanged.

Gate: fresh-process restore registers Audio compilation services without opening
an audio device or allocating a node. Failed loads leave existing sessions usable.

### 3. Encode a portable synth interface

- Add a small versioned extension codec/rebinding boundary. Audio owns its payload;
  core MIR owns graph IDs, validation and cross-module reference resolution.
- Encode parameter names/kinds, signal mapping, state offsets/size/alignment,
  output lanes and constructor/init/kernel/frame references by stable identity.
- Reconstruct the custom export and handler after graph hydration. Expose all
  cross-module callable synth functions to the native symbol mapper.
- Preserve inline namespaces within their owning file bundle. `DSP_common`
  exports `Filter` and `Reverb`; `Timezone` exports its own nested namespace.
  These need typed export metadata, not separate source files or initializers.
- Regenerate process-local metadata IDs, or replace their identity role with
  module revision plus binding identity. Do not persist the incrementing counter
  as a globally meaningful synth ID.
- Start with exported synths without captures. Audit capture AST semantics before
  supporting captured synths; represent required captures as typed bindings and
  layouts. Unsupported captures must reject the unit, never disappear silently.
- Include pmap, synth and synth_default metadata in subsequent gates; a callable
  constructor alone is not a complete imported synth interface.

Gate: decode without the producer AST, construct an imported synth, and use it
inside a new caller synth. Parameter maps and state layouts match source mode.

### 4. Integrate native partitions and initialization

- Preserve kernel bitcode linking before optimization so always_inline kernels
  remain available to cold owner compilation and newly generated caller synths.
- Track bitcode availability per compilation/JIT destination, replacing the
  process-wide `repl_bitcode_registered` shortcut for this path.
- Keep generated helpers private and expose only required cross-module symbols;
  independently linked owners must not duplicate kernel/runtime definitions.
- Key native code by engine Node/state-layout ABI, plugin/schema version,
  bitcode revision and existing target/codegen settings. Audit whether sample
  rate, buffer size or other engine constants are baked in; key baked values.
- Propagate plugin dependency revisions to modules using its handlers, including
  children imported by the module containing `dlopen`. Fingerprinting only the
  loader would leave their embedded kernel code stale after a bitcode update.
- Restore code before running import-site initialization. Allocate fresh Node,
  oscillator state and buffers per runtime instance. Never serialize live state,
  device handles, allocator callbacks or current process addresses.

Gate: a warm second caller skips imported synth generation and owner compilation,
while emitting its own new synth code. Changing a child synth or kernel bitcode
invalidates dependent owners and leaves unrelated modules reusable.

### 5. Validate live sessions and startup gains

- Test prelude and prompt imports, repeated opens, nested synths, mono/stereo,
  pmap/defaults, buffer resources and old nodes surviving a later redefinition.
- Preserve code until every live node/callback can no longer reference it. Audit
  host-loop shutdown separately from ordinary REPL teardown.
- Perform decoding, storage access, linking and compilation on the compiler/control
  thread. The audio callback must only execute already-published code.
- Exercise corrupt payloads, incompatible plugin versions, failed linking,
  bitcode replacement, fresh state and once-only device initialization.
- Reuse `test_repl_audio.py`, `test_audio_stereo_call.py`, `test_synth_buffers.py`,
  synth-default/library tests and headless rendering fixtures.
- Measure source, empty-cache and warm imports, then first node construction and
  rendering. Report frontend/synth-build/optimization/codegen/link/runtime costs
  separately where measured; compare output and runtime performance too.

Gate: measured warm startup savings on a synth-heavy library with unchanged audio
and no compilation or cache I/O on the audio thread.

## Keep separate

Lazy synth compilation is a separate optimization described in
[lazy_synth_compilation.md](lazy_synth_compilation.md). Cache the current eager
module-owned synth bundles first. This avoids coupling initial cache support to
a new demand compiler or making cache hits rebuild every synth definition.

`test/test_audio_module_cache.py` exercises the real audio library imports without
devices. It does not execute the full `fm_hmm.ylc` playback/scheduling workload.
