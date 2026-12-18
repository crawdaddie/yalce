# cache-jit review handoff

Reviewed against local `main` on 2026-12-18. HEAD was `44ba8fce` (native
output), following `6e619ae6` (module bundles). **Use the working tree.**
Most fixes below are uncommitted. Check `git diff main` and `git status --short`.
Preserve unrelated work. Read [AGENTS.md](../AGENTS.md). For bugs, reproduce
with a failing test before fixing.

The new tests `test/test_{module_plugin,module_store_reads,source_repl}.py`,
`test/fixtures/module_cache/provider.c` and the inspector launcher
`tools/inspect_module.ylc` were untracked. Include them when packaging the
changes. Check the untracked demo separately. `./se` is a local binary.

## Open findings in suggested order

1. **Concurrent writers can displace a valid bundle.** In
   [module_store.cpp](../lang/backend_llvm/module_store.cpp#L262), two producers
   can both miss. The second then moves the winner aside before publishing.
   A failed second rename can lose the winner. A stale `module_store_discard`
   can also delete a replacement. Serialize publication and repair per key,
   revalidate under the lock, and only discard the observed bad revision.
   Force the interleaving in a test. Today's two-writer test checks the final
   result, not continuous availability or preservation of the first winner.

2. **Remove the unused standalone loader first when changing MIR ownership.**
   [module_cache_run](../lang/backend_llvm/module_cache.c#L447) has no in-tree
   callers. Check external consumers before deleting it, its private `execute`,
   `fresh_graph`, and the non-live branches. Scripts and the REPL both use
   `module_cache_begin → prepare → lower → end` through
   [orc.c](../lang/backend_llvm/orc.c). Keep the host JIT alive for callbacks.

3. **Stop mutating canonical imported MIR.** [mir_build_program](../lang/mir/mir.c#L10150)
   borrows function/module pointers and rewrites generations. Caller passes
   run before partitioning. [owner_passes and mir_native_lower](../lang/llvm/module_abi.c#L248)
   hide bodies with `blocks.len = 0` and temporarily rename functions.
   If any new owner was compiled or repaired, [prepare](../lang/backend_llvm/module_cache.c#L815)
   decodes the entire new batch again, including hits. It also ignores failures
   from `decode_unit` and `mir_native_create` after linking. Check those results
   before committing state. Test a failed repair followed by a valid submission.
   Prefer immutable definitions, explicit lowering names/visibility, temporary
   owner pass data and caller-local type instantiation. Preserve initializer
   order, shared mutable globals, generic specializations and old closures.

4. **Measure REPL retention.** The working tree fixed full graph decoding on
   every prompt. [refresh_types](../lang/backend_llvm/module_cache.c#L701)
   still republishes module ASTs/operators and copies the type environment.
   `stage_submission` copies symbols into durable storage. Decoded and caller
   arenas accumulate until shutdown. Measure RSS over repeated trivial and
   failed submissions after one import. Check predicate/type-variable isolation
   before sharing more state. Some retention is needed for live closures.

5. **Unify dependency discovery.** [scan_imports](../lang/backend_llvm/module_graph.c#L34)
   scans imported source twice and duplicates lexer rules. Even `"open file"`
   can cause bypass. [module_plugin_prepare](../lang/backend_llvm/module_plugin.c#L46)
   counts `dlopen` in comments and requires exact line formatting. Reuse lexer
   tokens and retain graph edges from discovery. Keep warm hits free of full
   import parsing. Entry scripts now use the AST, but only a leading sequence
   of literal loads is prepared. Check late loads, relative paths, duplicate
   registration and constructor effects on fallback. Declared libraries load
   before provider validation. These edge cases need tests.

6. **Share bounded reads.** [Store](../lang/backend_llvm/module_store.cpp#L43)
   and [inspector](../lang/backend_llvm/module_inspect.cpp#L39) still duplicate
   read loops and limits. Preserve inspector diagnostics, quiet cache misses,
   and private-file checks only for executable cache inputs. C++ supplies LLVM
   SHA-256 and filesystem operations behind a C interface. No rewrite required.

## Changes already made

- Removed whole-script disk caching and its ORC hooks. Caller code still JITs.
  Unsupported imports fall back to source. Historical startup plans and
  benchmark snapshots describe earlier designs. The Math/Arrays/Lists nested
  generics fixture exercises fallback. Use `test_cross_module_cache.py` for reuse.
- Fixed the FIFO manifest hang after reproducing a timeout. Readers reject
  symlinks, special files, oversized files, truncation and growth, and retry
  interrupted reads. Bundle files must be private. Limits are 1 KiB for
  manifests and 64 MiB per artifact or compiler resource.
- Warm module hits now decode once. Type substitution copies module environment
  chains. Use `--debug-cache` to check `parse=0 infer=0 mir=0 native=0 decode=1`
  on all-hit runs. `--no-cache` is the source baseline.
- Audio owns its resource list through `MirExtProvider.resources`. The loader
  fingerprints provider resources and loaded images. Leading literal entry
  loads register before import compilation. Editor SF, Math and Str went from
  bypass to cold misses then warm hits. Missing-symbol diagnostics disappeared.
- `ylc --exe [-o app] script.ylc` builds for the host without running the script.
  The former separate task landed on this branch. Automatic linking is still
  uncommitted. [executable.c](../lang/backend_llvm/executable.c#L44) resolves
  used externs via [loaded handles](../lang/mir/mir_core.c#L2125), including
  indirect libraries. `--link` remains optional. The editor needs no link flags.
  Build requires `cc` and the original runtime archive. Shared libraries must
  remain available. Absolute search paths and forced `ylc_host_loop_register`
  retention merit follow-up. Relocation and macOS behavior remain unverified.

## Verification

These are focused checks run at different stages, not a full clean-suite pass.
Use a private temporary `XDG_CACHE_HOME` for manual cold/warm comparisons.

```bash
make -j4
make test_mir_unit test_mir_codec test_mir_function_metadata test_module_abi
for suite in cache_modes module_store_reads module_inspect module_plugin \
  module_cache cross_module_cache repl_module_cache audio_module_cache \
  module_namespaces module_operators nested_generics source_repl executable
do
  python3 "test/test_${suite}.py" || exit 1
done
make -C examples/audio_edit native
make -C examples/audio_edit test
```

The editor's headless playback and export matched JIT output on cold and warm
runs. A recording test exceeded six seconds on both old and new builds and
passed with a longer timeout. Physical audio and display hardware were untested.

At measurement time `./se` matched `examples/audio_edit/build/editor` byte for
byte. With the [SDL test hook](../examples/audio_edit/test_keys.c#L79), dummy
video and simulated audio, median launch to first present over 20 runs was
36.2 ms empty and 48.0 ms with a 10-second WAV. The user saw 8 ms on another
machine and 13 ms on another build. No cause established. Compare identical
inputs, drivers and timing boundaries before profiling dynamic loading, audio,
SDL, ImGui and first render. Native startup is independent of JIT cache hits.
