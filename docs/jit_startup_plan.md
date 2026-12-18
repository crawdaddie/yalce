# Startup compilation plan

Status: historical plan. Whole-script caching was replaced by module bundles.

Next milestone: [typed MIR and native module artifacts](module_cache.md), using
`std/Math.ylc` for cross-caller specialization tests. Object partitioning alone
does not provide the required reusable typed definitions.

Source/REPL regression coverage is now `test/test_source_repl.py`.

The first change moved eligibility into `jit_cache_probe` and enabled caching
the initial interactive script. The compiler supplies script/submission context;
the adapter decides whether to participate. Session and standalone objects have
separate, versioned identities. No MIR, inference or lowering changes are needed.
The original boundary was covered by the former `test/test_jit_cache.py`.

Keep subsequent work similarly isolated: CUDA reuse inside `Kernels`, and
reachability as an optional pass before LLVM lowering. Static synth demand needs
changes inside the Audio producer; a cache wrapper cannot skip work that producer
already performed. Cross-submission code reuse likewise needs explicit symbol
ownership, so it remains separate from this adapter.

Goal: shorten large-script startup and subsequent use without reducing DSP or
inference performance. Keep O3 as the comparison baseline. Measure compilation
separately from model loading, GPU transfers, device initialization and execution.

## Checked against the implementation

- The former object cache supported opt-in
  whole-script objects. Fresh-process probes confirmed miss/store/hit, including
  an Audio definition. Lowering and library loading still run on hits.
- Original eligibility excluded interactive sessions. The adapter now supports
  `build/ylc --cache -i loadqwen.ylc`, while later submissions still bypass it.
- ORC already uses per-input modules and persistent MIR definitions. However,
  `mir_register_durable_functions` registers earlier functions in each program,
  and `lower_mir` emits their bodies again. A base function named `older` appeared
  as `older.1` and `older.2` after an unrelated REPL print. Separate modules alone
  do not bound compilation to new code.
- [Audio declarations](../libs/audio_jit/audio_jit.c) eagerly build bundles.
  An unused `@Audio` probe emitted constructor, initializer, kernel and frame
  adapter definitions before optimization. A warm object hit cannot skip this.
- [Qwen](../loadqwen.ylc) calls `Gpu.compile` for ten entry points in the same
  `layer_source`. Each call creates an NVRTC program, compiles the entire source,
  obtains PTX and loads a CUDA module. The embedding source is separate.
- [The editor launcher](../examples/audio_edit/edit) currently selects O0 and
  does not request caching. Benchmark it separately from direct O3 launches.
- [REPL transaction notes](repl_jit_transactions.md) describe the older MCJIT
  architecture. Treat them as historical motivation, not implementation status.

These are source checks and small execution probes, not full-workload timings.
The existing Qwen compile and REPL module-call tests provide baseline coverage.

## 1. Measure the actual workloads

Add opt-in aggregate startup timing around `compile_source` and execution:

1. Parse/imports and inference.
2. MIR construction, specialization and Audio bundle generation.
3. MIR passes.
4. Bitcode dependency linking and LLVM lowering.
5. Cache validation, hashing and reading.
6. LLVM optimization.
7. Object generation, object linking and entry lookup.
8. Entry execution through application readiness.

Reuse the existing `PROFILE_LOWERING` instrumentation for diagnosis. Its
per-function output is too noisy for final performance measurements. Use
monotonic clocks and counters; separate instrumentation from normal execution.
Count generated MIR/LLVM functions, Audio variants, object bytes and NVRTC
compiles. Instrument object arrival to distinguish code generation from linking;
report combined time where the available boundary cannot separate them.

Fixtures:

- Qwen: noninteractive startup, initial `-i` script, then first `chat` and a
  second call. Record CUDA compilation, module loading, weights and tokenizer
  initialization separately. Use the existing kernel/forward parity checks.
- Audio editor: adapt its existing headless driver for direct O3 cold/warm runs;
  retain first-frame, first-command and playback checks.
- Synth library: import-only, one constructed voice, nested voice and many
  voices. Use `examples/synth_recipes`, with device initialization replaced by
  the existing no-device fixture. Include both mono and stereo.
- REPL: large base script followed by an unrelated expression, an earlier
  function call and a new generic specialization.

Run uncached, empty-cache and warm-cache processes with fixed build, CPU and
inputs. Keep compiler profiling runs separate from timed runs. Record repeated
medians and spread, peak memory and first-use latency. A cache hit must show
zero LLVM optimization and object-generation invocations.

Gate: rank costs for each workload before committing to speed targets. The
40–60 ms editor target in the startup proposal is not an established result.

## 2. Finish whole-script caching

Keep the existing post-specialization key boundary. Imports, compiler hooks,
global-slot assignment and durable definitions must still be reconstructed.

- Introduce a versioned cache identity with explicit compiler/runtime ABI,
  LLVM identity, optimization pipeline and actual JIT target/codegen settings.
  Verify host-feature queries agree with LLJIT; the pass target machine currently
  uses a separate generic target. Keep dependency identity conservative first.
- Audit embedded addresses, including instruction-form `inttoptr`, plugin IR
  and integer address flows. A constant-expression scan is not a portability
  proof. Bypass unsupported producers rather than serializing process state.
- Make probe outcomes explicit: bypass, miss, hit and failed load. Keep disk
  handling below the JIT/cache interface; the REPL should not manipulate files.
- Scope object capture to the intended module. Preserve ORC buffer ownership,
  release unused IR on hits and publish only after successful entry lookup,
  before invoking the entry point.
- Retry a failed cached load once using a fresh JIT with its symbol generators
  restored. Retain the already-lowered IR; do not rerun compiler hooks or entry
  effects. Current tracker removal ignores errors and reuses the same JIT.
- Test private directories, truncated/swapped objects, concurrent writers,
  interrupted writes and unavailable storage. Cache failure must fall back.

Gate: deterministic keys across processes, correct invalidation, identical
results and exactly-once initialization. Regression fixes start with a failing
test. Keep caching opt-in until workload validation passes.

## 3. Cache the initial interactive script

This is needed for the normal Qwen workflow. It is smaller than caching arbitrary
REPL submissions: the initial script starts from a fresh session and slot map.

- Add an explicit compilation kind for standalone script, initial session script
  and later submission. Start with one initial script only.
- Preserve interactive lowering conventions, names and linkage in its own key.
  Do not reuse a standalone object's bytes simply by relaxing the eligibility
  condition: interactive lowering changes function names and linkage.
- Keep MIR/type/import reconstruction on hits so later submissions can resolve
  earlier functions, synth definitions and globals.
- After a hit, test earlier-function calls, new specializations, imported sibling
  calls, redefinitions and a previously unused synth. Compare with a cache miss.
- Account for host-driven REPL sessions as well as `-i`; do not infer session
  semantics solely from whether the current entry prints a result.

Gate: cached Qwen startup followed by working REPL use. This milestone does not
solve the repeated-body generation described below.

## 4. Compile each CUDA source once

Native object caching does not cache NVRTC work performed by script execution.
This is an independent Qwen improvement and can proceed after baseline timing.

- Split `Kernels.compile_kernel` into module compilation and function lookup.
  Compile/load `layer_source` once, then resolve its entry points from that module.
  Keep the embedding source as a separate compilation unit.
- Give loaded modules explicit context-scoped ownership. Keep modules alive
  while functions are usable; clean up on failure and at session shutdown.
  Never persist CUDA handles or function addresses.
- Extend the existing CUDA stubs to count compilations/module loads and test
  multiple lookups, lookup failures, ownership and repeated REPL calls.
- Only then consider a disk PTX cache: key source, options, architecture, NVRTC
  identity and included-header identities. Reload PTX into the current context
  on every launch. Measure driver compilation/module loading separately.
- Keep the GPU cache behind the kernel abstraction. Reuse storage machinery
  only if useful; CPU objects and PTX require distinct formats and identities.

Gate: one compilation per distinct source/options combination per session,
unchanged kernel/forward results and no first-chat compilation surprise.

## 5. Generate synths on demand during lowering

Implement the staged design in [lazy_synth_compilation.md](lazy_synth_compilation.md).
This saves MIR and LLVM work on both misses and hits.

- Separate durable definition metadata from generated variants while retaining
  eager behavior first. Preserve lexical bindings and captures beyond the
  submission arena; never retain a temporary builder or mutable context.
- Route all uses through one demand API. Distinguish kernel/state demand from
  full-node demand with an enum. Track declared/building/ready/failed variants.
- Stop generating bundles at declaration. Nested calls demand child kernels
  and state layout; independent construction additionally demands adapters and
  constructors. Upgrade variants without regenerating existing pieces.
- Audit aliases, exports, partial application, `synth`, voice allocators,
  `synth_default` and `pmap`. Metadata-only queries should not require DSP code.
  Conservatively materialize constructor addresses that escape to ordinary code.
- Include specialization, capture layout, channel/rate requirements and
  definition version in variant identity. Keep state allocation per instance.
- Preserve old code/layouts for playing nodes after redefinition. Detect demand
  cycles and retain declaration type errors; report deferred errors at definition
  and use locations.

Gate: unused definitions emit no bundles; nested helpers emit only demanded
pieces; later REPL demand works; rendered samples match. No compilation or cache
I/O on audio callbacks. Static demand may compile both runtime branches.

## 6. Stop compiling unrelated functions

Use separate steps for one-shot reachability and cross-submission reuse.

First, compute conservative MIR reachability before LLVM body lowering. Start
from entry/initializers, required exports and escaping callbacks; follow function
references, specializations, closures, drop helpers and indirect-call candidates.
Keep imports and effectful initializers. Restrict initial pruning to standalone
execution; REPL-visible definitions must remain available for future demand.

Check effectiveness before broadening it: eager constructor references stored
by module initializers can keep otherwise unused synths reachable. LLVM DCE
also cannot recover time already spent constructing MIR or lowering bodies.
Demand-driven Audio generation is therefore a separate required change.

Next, replace blanket durable-function registration with demand from the current
submission. Retain definitions in compiler state even when no body is emitted.
This should make an unrelated REPL expression independent of base-library size.

Finally, reuse already-materialized concrete functions across submissions.
Introduce stable definition/version and specialization identities plus a session
registry of published symbols. Declare references in new LLVM modules; do not
carry old LLVM values across contexts. Existing internal, generation-suffixed
symbols cannot simply be reused as public JIT symbols. Design the linkage bridge
and closure/global dependencies before changing codegen.

Gate: unrelated submissions emit no older bodies; repeated calls reuse code;
new types produce new specializations; redefinition preserves old closures and
playing nodes. Cover recursion, module siblings, callbacks and drop helpers.

## 7. Reassess before adding finer caches or runtime laziness

Partition caching is justified only if small edits still trigger expensive
whole-script misses. Partition after specialization, using dependency identities
and explicit initializer order. Function names alone are not cache keys. Measure
lost cross-partition optimization and steady-state performance.

If warm startup is dominated by parsing/inference/MIR, evaluate a typed-definition
or frontend cache separately. It needs transitive import fingerprints, compiler
plugin dependencies and reconstructible compiler state. Moving today's object
lookup before lowering without that work would skip required hooks and state.

Runtime lazy compilation needs stable stubs and partitioning before optimization.
Do not introduce it merely to defer machine-code emission after whole-module O3.
For audio, prepare the complete callback dependency graph on a control thread.

## Implementation order and review checks

Start with timing and cache regression coverage. Then finish whole-script cache
correctness and initial-interactive-script caching. Address CUDA source reuse
and static Audio demand as distinct workload improvements. Follow with MIR
reachability and REPL code reuse, reprioritized by measured costs.

Before each change, identify the stage it eliminates, the workload that reaches
that path, retained side effects and lifetime obligations. After each change,
rerun its correctness tests and cold/warm/first-use measurements. Do not trade
startup gains for slower audio kernels, inference or interactive stalls.

Update the historical REPL document when its current architecture and remaining
reuse work can be described accurately. Keep runtime laziness, partition caches
and frontend serialization outside the first implementation series.
