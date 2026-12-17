# Imported module artifacts

The optional [module loader](module_loader.md) reuses independent typed MIR and
native objects across script → MathHelpers → Math. Plugins, AST-backed exports
and live REPL reuse remain unfinished. This document describes the broader target.

Implementation tracking: [checklist](module_cache_checklist.md).

## Artifact boundary

Store one immutable bundle per typed module revision:

- Manifest: format/compiler/plugin identities, source and transitive dependency
  fingerprints, export identity, and checksums for the other members.
- Typed MIR: export type schemes and predicates, generic bodies, concrete
  bodies, initializer, constants, closure layouts, and symbolic dependencies.
- Native object: initializer and module-owned concrete functions, including
  specializations demanded by the module itself.

Keep caller-demanded specializations with the caller artifact. A Math template
specialized by an audio module belongs to that audio module, not to Math's base
object. A specialization shared by callers may initially be duplicated. Its
identity includes the defining module revision, concrete types, constraints,
capture layout and codegen configuration. Deduplicate later.

Changing only the caller must leave Math's bundle reusable. Changing Math must
invalidate callers whose specialization or inlined code depends on its body.
Native extern addresses and mutable values are recreated per process.

## Required boundary changes

The current compiler builds imports inside a caller's `MirProgram`. The
[typed-MIR codec](mir_codec.md) and module loader establish a persistent
boundary. `type_ser` formats types; it is not that codec.

Keep the cache as an optional module-loader adapter, but establish these
prerequisites rather than persisting the current pointer graph:

1. Encode type, function, module and symbol references using artifact-local IDs.
   Preserve shared type variables, schemes, predicates and recursive references.
   Rebind builtins by identity; plugin-owned metadata needs a versioned codec or
   makes the module ineligible. Decode into a fresh arena and validate references
   before publishing exports.
2. Make specialization inputs self-contained. Calls now retain symbolic builtin
   names, and specialization can rebind missing builtin pointers without AST
   operator data. Int/Double arithmetic tests clear AST and builtin references
   before specialization. This is not a serialization round trip: audit remaining
   origin-dependent semantics before claiming source-free loads.
3. Give module globals stable symbolic identities. Current Math constants occupy
   caller-assigned `global_storage_array` slots. Remapping MIR IDs alone cannot
   relocate slot numbers already baked into an object. Use module-owned storage
   symbols or a module slot-map ABI, consistently for caller and module accesses.
   This choice needs a small lowering adapter; never key Math solely by source
   while its object still contains caller-specific slot numbers.
4. Record definition ownership and specialization demand ownership explicitly.
   `specialization_of` identifies a template, not the module that requested it.
   Source filenames and function-name prefixes are not sufficient ownership.
5. Link module objects before calling their initializers. Run each initializer
   once per session, in dependency order, preserving current import/open behavior.
   Retain typed definitions for later REPL specialization and version old code
   while closures or audio nodes still reference it.

The adapter needs narrow entry points at import resolution, MIR import
materialization and object submission. Inference and MIR passes should consume
the same hydrated types/functions whether built from source or loaded. The
uncached path remains the fallback for unsupported modules or invalid bundles.

## std/Math acceptance case

Use the real `std/Math.ylc`, with separate caller files and fresh processes.

1. Cold caller: integer `clamp`, `ilog10`, constants and native externs. Produce
   a valid typed-MIR/object bundle and execute initialization once.
2. Repeat caller: load both artifacts; counters prove Math is neither rebuilt
   into MIR nor optimized/code-generated again.
3. Different caller: Double `clamp`. Reuse Math's artifact and specialize from
   its decoded generic MIR into the new caller. No reparsing of Math to recover
   missing semantic information.
4. Array caller: `shuffle_ip` on Int and then Double arrays in separate callers.
   Exercise generic element types, loops, mutation and native dependencies.
5. Insert unrelated globals before importing Math. Its native object must still
   hit and Math constants/functions must use the correct storage.
6. Import under different caller paths; import and open through two dependencies.
   Preserve ownership and exactly-once initialization without duplicate symbols.
7. Edit a copied Math module: invalidate its bundle and dependent caller
   specializations. Change only a caller: retain the Math hit.
8. Restore into a REPL, then request a new specialization. Destroy the original
   build arena before decode tests so stale pointers cannot hide in round trips.
9. Reject partial bundles, invalid IDs, unsupported versions and mismatched
   MIR/object checksums. Atomically publish the manifest after both members.

Baseline checks passed for separate Int, Double and array callers. A combined
Int/Double `clamp` caller currently fails inference with an Ord Int/Double
constraint error even without caching. Track that separately; do not attribute
it to artifact loading or silently narrow the cache's type scheme.

The [nested fixture](../test/fixtures/module_cache/Helpers.ylc) imports Math,
Arrays and Lists. Its callers cover Int, Double and Int-to-Double mappings,
recursive folds, callback values, different preceding global-slot allocations,
and exactly-once helper initialization. Helpers owns its Double `Math.clamp`
specialization; callers determine the exported generic wrappers' types.

Run `python3 test/test_nested_generics.py` for uncached and whole-script cached
semantics. It does not yet test independent module reuse. Once the artifact
loader exists, require Helpers/stdlib hits when switching caller files, not
merely a hit when repeating the same whole script.

## Implementation sequence

### Typed-module extraction boundary

`lang/mir/mir_unit.h` provides `mir_unit_build(program, module, root_identity,
&unit)`, `mir_unit_view` and `mir_unit_free`. The view contains sorted exports
and their type schemes, a local initializer ID, owned functions, named globals
and symbolic dependencies. `mir_unit_fn_ref` maps function pointers to module
identity plus local index; `mir_unit_global_ref` maps live slots to module plus
export name. Externs and core builtins use names.

`MirFunction` records definition module, materialization module and ownership
generation. Cloning keeps the definition owner and records the active caller as
materialization owner. Reused specializations retain their first owner; partition
work must handle those cross-module references. Extraction rejects stale
generations instead of interpreting them through a new module table.

Function bodies and type schemes are **borrowed codec inputs**. Keep the program
and type arenas alive and unchanged until the view is freed. The codec must walk
semantic fields explicitly, replace references through this API and omit ASTs,
analysis caches, registry pointers, runtime state and process generations.
Paths are lexically normalized identities, not revision hashes. Extraction alone
does not establish a native ABI; the optional [native adapter](module_abi.md) now
provides module-owned symbols for decoded units.

Extraction rejects AST-backed/generic-module/custom exports, opaque type
constructors or unknown type metadata, plugin builtin payloads, sizeof/dlopen
and stale ownership. This is a Math-focused boundary, not a complete AST audit.
Root-module extraction and unsupported modules remain outside this first stage.

`make test_mir_unit` checks real Math exports and quantified schemes, stable
local IDs across caller slot/type changes, root-owned and Helpers-owned clamp
specializations, normalized nested import paths and explicit rejection cases.
Matching local IDs does not prove exported schemes remain immutable after caller
inference. The codec now supplies detached graphs; independent module hits now use canonical snapshots before caller inference.

### Next stages

The [typed-MIR codec](mir_codec.md) now passes fresh-process Math specialization
and native execution from a canonical import-only unit. The optional
[native ABI adapter](module_abi.md) now links the same Math object with distinct
caller layouts and supplies explicit session initialization. The
[object adapter](module_objects.md) now optimizes owner/caller partitions with
explicit target settings and publishes only successfully linked fresh JITs.
The [loader](module_loader.md) snapshots canonical interfaces before caller
inference and reuses independent MathHelpers/Math artifacts through explicit
foreign destination resolution. Cross-caller specialization, dependency edits,
diamonds and ordered initialization now have end-to-end coverage. AST-backed
exports, plugins and live sessions remain open.

Saving `.mir` text beside today's whole-script `.o` does not meet these checks.
Neither does rebuilding Math from source on every reported typed-MIR hit.
