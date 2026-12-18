# Imported audio module cache

Imported audio libraries use the ordinary typed-MIR/native-object bundle.
`DSP.ylc` declares its compiler plugin with:

```ylc
# module-cache-plugin audio_jit v2
let _ = dlopen "./libaudio_jit.so";
```

Discovery resolves the declared library and loads it before looking up its
provider name and schema version. Declared constructors must only register compiler
services. The provider's `resources` callback validates the library and returns
the files to fingerprint; audio owns its project-layout checks and resource list.
Undeclared loads and providers without cache resources retain source fallback.
All declared plugins load before graph keys are computed. `init_audio` remains
a runtime effect at the original import site.

Keys include the plugin, engine and kernel-bitcode contents. The bitcode
fingerprint applies conservatively to every unit in the graph, including
DSP_common, which imports no shared library itself. Identical declarations are
deduplicated. A loaded plugin whose image files have changed cannot publish new
bundles using stale handlers. Dependency fingerprints are checked again after owner
compilation, before linking/publication.

## Portable interface

The core extension registry binds a provider name and schema version. Audio owns
its synth schema; core encodes bounded words, strings and symbolic function
references. The descriptor preserves parameter names/kinds, signal mapping,
resource offsets, state size, output lanes, constructor, initializer, kernel, frame
adapter and block adapter. Metadata IDs are regenerated. Handler addresses,
ASTs and live nodes are never serialized. Captured ASTs reject the unit.

Rebuild native hosts with the v2 engine. The optional block callback changes
`sizeof(Node)` and the offset of inline state. The engine passes a half-open
frame range to the callback and falls back to frame dispatch when absent.

Inline namespaces, qualified globals and operator names remain inside their
owning file bundle. Reexports preserve those namespaces and shared storage.
Constructor/kernel helpers and reusable concrete specializations have stable
module symbols. Caller-created synths and specializations remain in memory.
Every compilation links kernel bitcode before optimization and keeps its helper
definitions private.

Single-script and interactive compilation share the persistent host JIT. A
plugin may enter an audio/GUI host loop at runtime without losing earlier code.
Unsupported GUI plugins still use source compilation. Cache reads, decoding,
linking and compilation run on the control thread, never the audio callback.

## Validation and limits

`test/test_audio_module_cache.py` checks distinct cold/warm callers, source sample
parity, mono/stereo output, new parent synths, independent phasor state, parameter
maps/defaults, namespace calls, prelude/prompt imports and a runtime transition
into the REPL. It imports the actual DSP and Timezone sources with a test-only
`init_audio` replacement, verifies one initializer call and requires zero
parse/infer/MIR/native owner counts on hits. It also checks malformed descriptors
and plugin/kernel-bitcode invalidation in a copied project layout.

Namespace and operator tests cover nested mutable storage/reexports and imported
operators. Existing stereo, buffer and REPL audio tests retain source coverage.
The cache test does not open devices or establish callback shutdown safety.
Captured exported synths, arbitrary plugin schemas and generic AST-backed module
expressions remain unsupported. Buffer-resource caching and live audio/GUI
shutdown need further acceptance coverage. Per-submission retained graph copies
still increase REPL memory use.

Loaded-image build identities also cover unrelated runtime-loaded libraries.
Adding such a library can therefore force a later import to bypass a pinned
session revision. Concurrent compiler-resource edits are rejected when observed
at the validation boundary; bitcode is not held as an immutable file snapshot.

## Startup measurement

Final-binary medians, five fresh processes per mode, `-O3`, pinned to CPU 0:

| Workload | No cache | Empty cache | Warm cache |
| --- | ---: | ---: | ---: |
| DSP/Timezone import and render | 1.353 s | 6.381 s | 0.165 s |
| Unchanged `fm_hmm.ylc` | 1.461 s | 6.434 s | 0.299 s |

These are whole-process wall times through exit, including a checked 32-frame
silent stereo render. A test preload replaces device initialization and scheduled
playback; the original scripts remain unchanged. Filesystem pages are warm.
Every warm run verifies zero parse/infer/MIR/native counts for all five imported
owners. Caller compilation still runs. Empty-cache construction remains slower
than source compilation.

[Chart](audio_cache_benchmark.html), [raw samples and fingerprints](audio_cache_benchmark.json).
Reproduce with `python3 test/bench_audio_cache.py --rounds 5 --cpu 0`.
