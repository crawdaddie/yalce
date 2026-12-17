# Optional imported-module loader

Caching is enabled by default. Eligible scripts and interactive sessions reuse imported-module bundles;
unsupported initial scripts can use the whole-script object cache.
Use `--no-cache` to disable both caches and `--debug-cache` to print cache events.
Debugging does not re-enable a disabled cache. `--cache` remains an explicit enable
flag; `--cache-debug` is a compatibility alias for `--debug-cache`.
`YLC_MODULE_CACHE` no longer controls caching or diagnostics.

```sh
build/ylc caller.ylc
build/ylc --debug-cache caller.ylc
build/ylc --no-cache caller.ylc
```

A different caller can hit both MathHelpers and Math while generating new generic
specializations. Each module reports its own counters:
`module-cache hit … parse=0 infer=0 mir=0 native=0`. Caller compilation, source
reading/hashing and typed-graph decoding still run on hits. Debug output reports
`recompile` with the module path before source work, `stored` after publication,
`retained` when another writer already published, and `bypass` on unsupported
scopes or unavailable storage. A failed write is never reported as stored.
The summary also includes `decode`; a fully warm initial graph decodes each unit three times,
for initial hydration, canonical owners and refreshed caller schemes.

## Graph and ownership

`module_graph.c` snapshots sources, discovers file imports, rejects cycles and
undeclared plugins, and computes keys in dependency order. Its bounded lexical scanner uses
`ast_import_stmt` for the parser's relative-path/base-directory resolution without
parsing imported source. Keys include source, path, native/RC settings, compiler
and runtime image identities, and ordered direct-child revisions. Child revisions
cover their own dependencies. A parent edit preserves child hits; a child edit
invalidates dependent parents. Cold parsing consumes the same source snapshots.

`module_cache.c` owns the persistent script/REPL session. It loads modules in dependency
order through the existing `module_set_loader` callback. On a miss, the capture
callback builds and encodes an import-only unit before its caller can mutate its
schemes. Before another inference consumer, the loader decodes canonical bytes
again. Owner compilation and caller specialization therefore use separate graphs.

`mir_codec_decode_into` borrows a destination prefix and owns its appended arena.
Module/function references resolve by module identity and local function index;
new module/function IDs follow the prefix. Failed decoding leaves the destination
unchanged. Definition ownership can point into a dependency while materialization
ownership remains with the importing helper. Module exports/reexports and globals
resolve through the same graph. All arenas survive until the fresh JIT is gone.

`MirCtx.imports` seeds that graph before caller IDs are allocated. Native mappings
cover all graph revisions. Each owner object emits its own definitions, globals
and helper-demanded specializations; dependencies remain external references.
Caller-demanded specializations stay in the caller object. Thus a parent object
does not duplicate its dependency's code or storage.

## Initialization and fallback

Import wrappers call a session bridge with the imported revision. The bridge
selects its registered initializer and runs it once. Wrappers inside owner bodies
stay at their original import sites: parent effects before an import run before
child initialization. Registry entries do not eagerly initialize dependencies;
the source graph is validated before execution. Direct imports, aliases and
two-parent diamonds share storage and initialization.

Owner objects and initializer roots are validated in an unpublished JIT, then
loaded transactionally into the persistent host JIT before runtime effects. A corrupt pair rebuilds from source.
A link failure discards the unpublished JIT and retries the ordinary source
pipeline. Unsupported MIR/AST semantics also fall back; exports are never dropped
to force acceptance. No initializer executes during decoding or linking.

Bundles live under `$XDG_CACHE_HOME/ylc/modules`, otherwise
`$HOME/.cache/ylc/modules`. `module_store.cpp` owns secure filesystem access and
atomic paired publication. Manifests check the key and both member checksums;
object restoration and linking provide further validation. Build identities hash
loaded-image stat identities rather than rereading LLVM. Unavailable storage
permits execution and reports a storage bypass.

## Interactive lifetime

Both `ylc -i prelude.ylc` and prompt imports use the same bundles as standalone
scripts. Resolved file identities are absolute lexical paths; symlinks retain
their relative-import directory. Imported revisions stay pinned for the session.

The adapter prepares interfaces before inference, seeds stable decoded definitions
into each submission, and lowers through the same module-native mappings. Owner
objects are validated in an unpublished JIT, then added to the live JIT with a
resource tracker. A failed native batch is removed. A checksum-valid foreign object gets one
rebuild from its validated typed unit before source fallback. No initializer runs during
loading; import-site wrappers use the persistent once-per-session registry.
Validated owners can remain loaded after a failed caller, still uninitialized.

Cached submissions stage root bindings and global-slot allocation, publishing
them only after caller linking succeeds. Caller link failures remove that
submission's resources. This is not a general rollback of source inference or
plugin registration: source type graphs can still be shared. Cached imported
schemes are decoded separately before each submission, preserving canonical
predicates for later Int/Double specialization.

Module substitution now copies member entries before rewriting types and
predicates, including nested modules. Caller substitutions leave shared definitions
intact. The separate decoding remains until the other inference/native consumers
have been checked; this change alone does not establish graph-wide immutability.

Decoded definitions, caller MIR arenas and JIT code remain alive until session
shutdown. Old closures retain their code after redefinition and after later
imports grow the graph. Module globals share one owner within a session and start
fresh in another session. Already-loaded calls require neither module sources nor
bundle files. Later unsupported source imports preserve existing cached owners;
a module already handled by source stays on that path.

Prompt-demanded specializations live only in session memory. They neither rewrite
module bundles nor create caller cache files. Disk hit/miss counters appear only
when an owner first loads. Warm hits still decode, validate and link objects.
Subsequent submissions currently decode and retain a complete scratch type/MIR
graph to refresh schemes. Memory therefore grows with submissions and imported
graph size; reclamation and a smaller scheme-only copier remain future work.
The host-loop callback uses the same submission path on its control thread;
cache work does not run in audio callbacks.

## Supported scope and limits

The nested acceptance gate is script → MathHelpers → Math. It covers helper-owned
concrete demands, caller-owned generic demands, callbacks, module/concrete
reexports, changed caller layouts, aliases, independent objects, shared mutable
storage through the native ABI, dependency invalidation, shared array mutation and effect ordering.

Undeclared plugin modules, multiple input scripts,
object emission, test mode and dump/debug modes bypass. Arrays/Lists AST-backed exports remain unsupported;
the existing Helpers fixture retains its source fallback. This does not fix the general inference problem where sharing schemes within
one submission mutates predicates.

Discovery accepts at most 256 modules and conservatively rejects ambiguous/local
opens, cycles, undeclared plugin text, unterminated quoted sections and import/open text in
quoted sections, including interpolations. Comments/strings can therefore cause
harmless bypasses. This scanner is an eligibility guard, not a second language
parser.

Warm loads append to a clean graph and decode each unit twice. After a source
miss, the loader refreshes and retains the preceding canonical graph to discard
inference mutations. Cold decode time and retained memory can therefore grow
quadratically with graph size. Large-library readiness and benchmarks require
limiting snapshots to dependency closures and reclaiming completed generations.
No large-library startup claim follows from this gate.

## Validation

`python3 test/test_cross_module_cache.py` covers independent nested cold/warm hits,
new caller types, concrete/module reexports, callbacks, parent edits, semantic child
edits, caller edits, direct/transitive sharing, two-parent diamonds, import-site
effect order, corrupt child/parent pairs, failed linking without duplicate effects
unsupported AST fallback, interpolation-import bypass and flag-only diagnostics.

`python3 test/test_module_cache.py` retains the leaf gates: arrays, callbacks,
source/settings invalidation, corrupt/swapped pairs, concurrent writers,
unavailable storage and interactive prelude reuse. Codec tests cover foreign ownership,
module references, destination ID mapping, duplicate identities and failed/truncated
append transactions. ABI tests cover independent objects and shared storage.

The existing [acceptance report](module_cache_acceptance.md) and benchmark results
remain historical leaf measurements. They do not measure nested graph startup.

`python3 test/test_repl_module_cache.py` covers standalone/prompt/prelude bundle
sharing, cold writes, later specializations, unchanged artifacts, prior bindings,
nested imports, ordered once-only initialization, shared state, closures and
redefinition, type/parser/link failures, corrupt-object repair, mixed unsupported
imports, deleted source/bundle files, and cache controls. It poisons malloc memory
to catch uninitialized exported metadata. Existing REPL persistence/module-call
and audio tests remain regression gates.

## Audio plugins

[Imported audio bundles](audio_module_cache.md) support the declared audio_jit
provider, DSP_common/DSP/Task and Timezone, including inline namespaces and
operator names. Plugin/engine/bitcode revisions participate in graph keys. All
single-script compilation uses the persistent JIT because plugins may enter a
host loop at runtime. Unsupported plugin loads retain source fallback.
