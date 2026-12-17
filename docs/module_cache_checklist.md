# Module cache implementation checklist

Goal: reuse imported modules as **typed MIR plus native objects**, while placing
caller-requested specializations in the caller's artifact. Cache by default;
`--no-cache` selects the source pipeline and `--debug-cache` enables diagnostics.

Design: [module_cache.md](module_cache.md).

## Completed foundation

- [x] Isolate whole-script cache eligibility; allow the initial interactive script.
- [x] Retain symbolic builtin names in MIR calls and rebind during specialization.
- [x] Test Int/Double arithmetic specialization with AST and builtin pointers removed.
- [x] Establish `std/Math` semantic baselines.
- [x] Add script → Helpers → Math/Arrays/Lists fixtures with Int, Double and
  Int-to-Double callers, higher-order calls, folds and different global layouts.
- [x] Verify those fixtures uncached and through the existing whole-script cache.

**Implemented:** a Math-qualified typed-MIR codec, optional native storage/symbol
adapter, explicit initializer registry, optimized independent Math/caller objects,
and transactional fresh-JIT linking.
**Implemented task-5 slice:** optional dependency-graph lookup, canonical
snapshots, paired per-module storage and fresh-JIT execution. Different callers
reuse MathHelpers and Math independently. See [loader scope](module_loader.md).
**Implemented:** live REPL/prelude imported-unit reuse with retained MIR/code.
**Implemented:** declared audio plugin hydration, synth descriptors, inline
namespaces and operator metadata.
**Not implemented:** AST-backed Arrays/Lists exports or arbitrary plugin schemas.

## 1. Define the portable module unit

- [x] Define a module-local representation of exports, initializer, owned
  definitions, imported references, generic bodies and specialization ownership.
- [x] Expose semantic identities separately from explicitly borrowed MIR/type
  graphs. Detached graphs and omission of transient fields belong to the codec.
- [x] Record template identity separately from specialization-demand owner.
  A specialization demanded inside Helpers belongs to Helpers; one demanded
  by its importing script belongs to that script.
- [x] Give globals module-local symbolic identities; do not persist the caller's
  `global_storage_array` indices as module ABI.
- [ ] Audit AST-dependent semantics beyond builtin operators. Preserve required
  semantics explicitly or reject the affected unit; never silently omit them.
- [x] Reject known unsupported plugin/type metadata, AST-backed exports,
  generic-module expressions, sizeof/dlopen and stale ownership generations.
- [x] Integrate unsupported-unit rejection with source fallback.

Gate: importing Math from different callers yields the same base module unit;
caller-specific type choices and slot allocations are absent from its identity.

Local identities passed for Math through direct Int/Double callers and Helpers.
This does not prove schemes remain immutable after caller inference. The API is
an extraction view; task 2 adds detached encoding. Broader AST auditing remains
open; eligibility must expand only with codec tests.

## 2. Implement the typed-MIR codec

Depends on task 1. Keep encoding/decoding in a dedicated MIR-layer component.

- [x] Specify a versioned, bounded format with explicit graph IDs and node kinds.
  Do not serialize raw structs or pointer values.
- [x] Encode shared/recursive types, export type schemes, quantified variables,
  trait predicates, closure layouts, function signatures and ownership metadata.
- [x] Encode generic and concrete bodies, blocks, values, operands, terminators,
  constants, function references, module exports and initialization dependencies.
- [x] Encode builtin/import references by stable identity. Resolve them against
  the current registry; reject missing or incompatible definitions.
- [x] Decode into a fresh, owned arena; remap IDs and freshen type variables
  consistently before publishing any symbols to the compiler.
- [x] Validate bounds, enum tags, graph references, vector lengths and control-flow
  references. Reject truncation, unsupported versions and unknown metadata.
- [x] Write/read in separate processes, destroying the producer's state. Check
  meaningful semantic equality rather than pointer addresses or dump formatting.
- [x] Specialize decoded Math templates at a new type without reparsing Math.
  Include generic comparisons, arithmetic, arrays, recursion and callbacks.

Gate passed for canonical, import-only Math: fresh-process decode, new Double
specializations, LLVM verification and native execution. See [format/API handoff](mir_codec.md).
Foreign function/template/module hydration now resolves explicit destination IDs.
General plugin/AST coverage remains open. Format version pins core builtin semantics; missing names
and non-core payloads are rejected.

Existing inference can mutate exported predicates after caller use. These tests
encode before that use; the graph loader now snapshots at that boundary.
The codec does not erase predicates to mask this limitation.

## 3. Establish relocatable module storage and symbols

Depends on task 1; can be developed alongside task 2 after agreeing the format.

- [x] Use module-owned global symbols in the optional decoded-unit adapter.
  Route module and caller accesses through the same revision-qualified symbols.
- [x] Preserve shared mutable state and fresh storage per JIT/process. Provide
  explicit once-per-session initialization with ordered dependencies.
- [x] Define collision-free revision/local-function symbols. Keep old code and
  storage distinct while a newer revision coexists; reclamation is out of scope.
- [x] Keep local helpers with owners; expose concrete helpers needed by portable
  templates. Keep caller-demanded specializations private to their caller.
- [x] Link the same Math object with callers having different legacy global
  layouts; test rrand, repeated registration and registry-level diamonds.
- [x] Integrate repeated import/open aliases and foreign-module diamonds through
  the artifact loader, including import-site effect ordering and shared storage.

Gate passed for decoded Math: the same object bytes link with two independent
caller objects, with shared storage and fresh state in separate JITs/processes.
The default source pipeline remains unchanged. See [ABI/API handoff](module_abi.md).
The registry provides exactly-once behavior only when the session owner uses it;
the graph loader now invokes it at import sites.

## 4. Produce independently linkable objects

Depends on tasks 1 and 3.

- [x] Lower module-owned concrete definitions and their required helpers into a
  separate LLVM unit. Keep generic bodies in typed MIR for later demands.
- [x] Place caller-demanded specializations with their caller, including helpers
  and closure layouts needed by those specializations.
- [x] Optimize each native partition before object generation. Preserve external
  references and avoid accidental copies of mutable globals or initializers.
- [x] Expose an unambiguous key descriptor covering supplied typed-unit,
  specialization dependency, compiler/runtime fingerprints and actual LLVM,
  target, CPU/features, layout and optimization/codegen settings. Fingerprint
  calculation and manifest verification belong to the loader.
- [x] Link required objects and resolve roots before publishing a fresh JIT.
  Copy buffers; discard the unpublished namespace on failure.
- [x] Resolve foreign partitions in fresh-JIT transactions.
- [x] Support transactional extension of live JITs.

Math gate passed through the [production object API](module_objects.md): optimized
owner/caller objects link independently, retain shared storage and recover failed
loads. The Math-only nested gate now passes through destination resolution and
independent objects. Arrays/Lists and measurement of lost cross-module
optimization remain open.

## 5. Add the optional artifact loader

Depends on tasks 2–4.

- [x] Snapshot canonical module interfaces before caller inference; owner and caller
  use separate decoded graphs. General inference scheme cloning remains separate.
- [x] Look up dependency-ordered imports before source inference; hydrate export
  schemes and seed their definitions into caller MIR.
- [x] Fingerprint source snapshots, build/runtime images and native/RC
  settings independently of callers. Transitive revisions are included; plugins bypass.
- [x] Extend fingerprints and hydration to transitive source dependencies.
- [ ] Extend fingerprints and hydration to plugins.
- [ ] Restore required library/plugin registration without replaying runtime
  initialization during decoding. Keep compile-time and runtime effects distinct.
- [x] Store immutable typed MIR and object artifacts in private cache storage.
  Publish a manifest only after both are complete and validated.
- [x] Treat missing, corrupt, incompatible or unsupported artifacts as misses;
  fall back to source without partially publishing compiler state.
- [x] Add module-level hit/miss/bypass diagnostics and stage counters so a
  whole-script hit cannot be mistaken for imported-module reuse.
- [x] Retain definitions for later REPL specialization and retain code referenced
  by live closures or audio nodes.

Math gate passed: a second caller loads its typed MIR/object, skips imported
parse/inference/MIR construction/native compilation, and generates a new type
specialization. Repeated import/open initializes once at the original import site.
REPL/prelude reuse now retains definitions and old code until session shutdown.
Prompt specializations remain in memory; imported bundles remain unchanged.
Task 5 remains partial for AST-backed exports and plugins.

## 6. End-to-end acceptance and invalidation

The [leaf acceptance report](module_cache_acceptance.md) records the completed
Math subset, measured startup and explicit gaps below. It does not complete
general task 5 or 6.

- [ ] Extend `test/test_nested_generics.py` to assert independent artifact hits
  when switching among callers, not just repeating the same script.
- [ ] Exercise helper-owned Math specializations and caller-owned generic
  specializations through Math, Arrays and Lists.
- [x] Edit only a caller: imported artifacts hit. Edit MathHelpers: unchanged
  Math hits. Edit copied Math semantics with preserved mtime: dependent
  helper-owned specializations invalidate and their results change.
- [ ] Change target/build/plugin identities and optimization flags; invalidate
  the affected artifacts without accepting incompatible native code.
- [ ] Cover corrupted/mismatched MIR-object pairs, concurrent writers, interrupted
  publication and unavailable storage.
- [x] Run cached initial REPL scripts, request new types, redefine bindings and
  check old closures/nodes retain their behavior.
- [ ] Benchmark cold/warm startup and first use on Qwen and synth-heavy code.
  Separate frontend, specialization, optimization, codegen and runtime startup.
  Do not count NVRTC reuse as a benefit of the native object cache.

Completed leaf evidence: cross-caller Int/Double hits; arrays/callbacks; aliases
and initializer order; copied-source and `-O0`/`-O3` invalidation; corrupt/swapped
pairs, concurrent writers and unavailable storage; three Math startup workloads.
Additional graph evidence: nested cross-caller hits, module/concrete reexports,
callbacks, two-parent diamonds, shared array mutation, parent-before-import effects,
corrupt parent/child repairs and failed-link fallback without duplicate effects.
Live-session gates cover later types/imports, mutable state, closures/redefinition,
failed submissions and deleted artifacts. Build/plugin/CPU replacement and
process-kill publication still need coverage. Aggregate counters are not stage timings.

## Suggested task boundaries

Tasks 1 and 2 form the first implementation sequence. Task 3 can proceed once
task 1's ABI is settled; task 4 follows it. Integrate task 5 only after codec and
native partition tests pass. Task 6 owns acceptance coverage throughout.

Any delegated implementation should touch only its assigned layer, preserve the
uncached path, and report exact tests and remaining unsupported cases. Regression
fixes require a failing test before the fix. Task 1 was implemented by the first
serial subagent; subsequent tasks must wait for its handoff.

## Resume here

Tasks 1–4, leaf loading and the Math-only cross-module task-5 gate have APIs/tests.
Run `make test_mir_unit test_mir_codec test_module_abi`,
`python3 test/test_module_cache.py` and `python3 test/test_cross_module_cache.py`.
See the [loader handoff](module_loader.md).

Next audit AST-backed Arrays/Lists exports, reduce cold full-prefix decoding
and retained graph generations, then expand acceptance. Plugin hydration, scheme-copy efficiency and session memory reclamation remain
open. Live sessions retain every decoded/caller arena until shutdown. Existing benchmark data measures the
leaf loader only; nested and large-library startup remain unmeasured.

## Audio integration

- [x] Reuse imported synth objects across independent callers.
- [x] Restore declared audio compiler services without device initialization.
- [x] Preserve capture-free synth layouts, code references and parameter metadata.
- [x] Keep namespaces/operators in file bundles and generated prompt code in memory.
- [x] Retain script code when runtime plugins enter interactive mode.
- [ ] Qualify captured exports, buffer-resource caching and live host shutdown.

See [audio coverage](audio_module_cache.md) for acceptance tests and limits.
