# From YLC source to running code

A JIT cache hit reuses **an imported module**. The script or REPL input still
compiles. A native build compiles the script and its imports together. Full
link-time optimisation (LTO) also exposes runtime bitcode to LLVM.

```text
script or REPL input
  |
  parse caller -> prepare imports (eligible JIT sessions only)
  |                |
  |                +-- hit  -> decode typed MIR + restore machine code
  |                +-- miss -> compile import -> typed MIR + machine code
  |                +-- bypass -> resolve from source during inference
  |
  infer types -> build and specialise MIR -> MIR passes
  |
  lower to LLVM IR + link requested kernel bitcode -> LLVM passes
  |
  +-- JIT        -> ORC compiles caller, resolves symbols -> run entry
  +-- --emit-obj -> host object
  +-- --exe      -> add main -> host object + runtime archive -> executable
  +-- --exe --lto -> add main -> bitcode + runtime bitcode -> LLD -> executable
```

## Follow one invocation

[main.c](../lang/main.c) selects the output mode.
[orcjit](../lang/backend_llvm/orc.c) creates an LLVM ORC LLJIT instance,
a host target machine, a type environment and a persistent top-level MIR
scope. Scripts, terminal prompts and prompts inside a plugin's host loop
use the same `compile_source` path.

1. **Parse the caller.** Each submission gets a fresh LLVM context and module
   with the host target and data layout. Parsing produces an abstract syntax
   tree (AST) and registers imports.
2. **Prepare imports.** The [loader](module_loader.md) makes eligible modules'
   types, operators, definitions and native symbols available before caller
   inference. Source imports go through ordinary import resolution.
3. **Infer types and build MIR.** [The MIR builder](../lang/mir/mir.c) turns
   the typed AST into functions, blocks and instructions. It resolves concrete
   uses of generic functions. Imported definitions form a read-only prefix.
   A caller can specialise a generic from that prefix for a new argument type.
4. **Run MIR passes.** `mir_run_passes` resolves named field accesses, infers
   parameter uses, analyses escapes and, by default, inserts Perceus reference
   counting operations. Caller passes skip imported function bodies.
5. **Lower and optimise.** [Lowering](../lang/llvm/lowering.c) emits LLVM IR.
   Cached callers reference owner symbols. Compilation units that request
   kernel bitcode link it here. `--verify-ir` checks caller IR before
   [module_passes](../lang/backend_llvm/jit.c) runs LLVM's selected pipeline
   (default `-O3`, debug symbols force `-O0`).
6. **JIT and execute.** ORC receives the caller IR under a resource tracker.
   Looking up its unique entry triggers machine-code generation and symbol
   resolution. A failed link removes the submission's resources. On success
   the host commits staged bindings, then calls the entry. Native output
   branches off before this step.

## What the cache saves

Caching defaults on for a single script and the REPL. `--no-cache`, multiple
scripts, test mode, debug symbols, MIR/IR dumps and native output bypass it.
`--debug-cache` only enables diagnostics.

[Discovery](../lang/backend_llvm/module_graph.c) reads source snapshots and
scans imported files for `import`, `open` and `dlopen`, skipping comments and
quoted text. It retains dependency edges and processes children first.
The entry AST supplies leading literal library loads. Unsupported plugin loads,
cycles or dependencies inside interpolation can force source fallback.

A module key covers its resolved path, source, ordered child revisions,
compiler/runtime identities, plugin resources, target settings, optimisation
pipeline and reference-counting mode. Editing a child invalidates its parents.
Editing only the caller preserves eligible imports.

The [store](../lang/backend_llvm/module_store.cpp) uses
`$XDG_CACHE_HOME/ylc/modules` or `$HOME/.cache/ylc/modules`. Each revision has
a manifest with the key and checksums, plus two files.

| File | Why the caller needs it |
| --- | --- |
| `module.mir` | Typed definitions, exports and generic bodies for inference and specialisation |
| `module.o` | Machine code for the module's definitions, globals, initialiser and specialisations it requested |

For example, if a helper calls a generic on integers, its object can contain
that concrete implementation. A script requesting a new double version emits
it in the caller. The script leaves both disk files unchanged.

- **Miss.** Parse and infer the imported snapshot, build MIR, encode the
  [typed unit](mir_codec.md) before transforms and decode it into the session.
  [Owner compilation](../lang/llvm/module_abi.c) copies the bodies it needs to
  transform. It optimises and emits a separate [object](../lang/llvm/module_object.c).
- **Hit.** Validate the pair, restore the object and decode the typed unit.
  This skips import parsing, inference, MIR construction and code generation.
  Reading source, hashing, decoding, linking and caller compilation remain.
- **Mixed graph.** A new owner decodes once whether its dependencies hit or
  miss. Later prompts with no new imports reuse the session graph directly.

[The cache manager](../lang/backend_llvm/module_cache.c) probes the dependency
closure in a temporary JIT before adding new objects to the live JIT. Invalid
pairs miss. If native linking fails, it can rebuild objects from valid typed
MIR and retry once before falling back to source. It registers initialisers
and writes rebuilt bundles after successful loading. Storage failure need
not prevent execution. Concurrent publishers and stale repairs can still
replace or remove another process's valid bundle.

## REPL lifetime and effects

Loading an object does not run its YLC initialiser. Import-site wrappers
request initialisation once per revision in the session. Two parents importing
the same child share its globals. Plugin library constructors can run earlier,
during discovery.

Cached submissions stage root bindings and global slots until entry lookup
succeeds. This protects earlier bindings on a failed caller link. Runtime
effects after commit, plugin registration and general source inference have
no such rollback guarantee.

Loaded revisions stay pinned. Redefining a function leaves earlier closures
pointing at their original code. Caller MIR and JIT code accumulate until
shutdown. Restart the session to pick up changed imported source.

## Where LLVM can inline

| Mode | Code visible together to LLVM |
| --- | --- |
| Cached JIT | One owner or caller at a time, including its specialisations and linked kernel IR |
| Source JIT | Caller and imports compiled from source in that submission |
| `--exe` | Script and source imports before native object emission |
| `--exe --lto` | Script, source imports and selected runtime bitcode at final link |

An already compiled object supplies addresses, not LLVM function bodies.
ORC can resolve a call into that object, but the caller's LLVM passes cannot
inline across that boundary.

### Audio DSP

The [audio plugin](../libs/audio_jit/audio_jit.c) generates a constructor,
initialiser, kernel, frame adapter and block adapter for a synth. The block
adapter loops over frames inside generated code. LLVM can inline the frame
adapter and helpers from `osc_kernels.bc` into that loop. This works in the
JIT and native builds. A warm owner already contains the resulting machine
code. [Audio bundles](audio_module_cache.md) preserve function references
and layout metadata. Live nodes and sample state are created at runtime.

The [engine](../libs/engine/engine_core.c) checks `node->block_perform` at runtime.
When present it calls it once for `[frame_offset, frame_count)`. Otherwise it
calls `frame_perform` per frame when available. This choice belongs to the
engine. The loop covers one node and does not fuse separately scheduled nodes.
Compilation and cache I/O run on the control thread.

### Native linking and full LTO

Both native modes internalise script helpers and global storage before LLVM
optimisation. [Executable emission](../lang/backend_llvm/executable.c) adds
a C `main` that sets runtime arguments and invokes `__ylc_main`.

- **Ordinary link.** LLVM emits machine code. `CC` (default `cc`) links it
  with `libylc_runtime.a` and required libraries.
- **Full LTO on Linux.** The [runtime-lto target](../Makefile) uses matching
  Clang and llvm-ar to archive LLVM bitcode for the standard runtime,
  coroutines, common helpers, persistence and the runtime-only part of
  audio_jit. Rebuild this archive after runtime changes. YLC writes the
  optimised script as bitcode. Clang invokes LLD with `-flto=full`,
  `-fuse-ld=lld` and the selected optimisation level. LLVM can inline
  across the script/runtime boundary, propagate constants and eliminate
  unused code before emitting machine code.

Both modes discover shared libraries for used externs and accept extra
arguments after `--link`. Shared engine, GUI and editor libraries remain
outside LTO and must be available at runtime. The executable needs no YLC
cache or compiler. LTO offers no guaranteed throughput or startup gain.

## Reproduce a cold and warm run

From a built checkout on Linux, use a fresh cache to leave existing entries
alone. The native LTO step requires Clang, LLD and llvm-ar in the selected
LLVM toolchain's bin directory.

```bash
(
  set -e
  d=$(mktemp -d)
  trap 'rm -rf "$d"' EXIT
  export XDG_CACHE_HOME="$d/cache"
  cat > "$d/demo.ylc" <<'YLC'
import test/fixtures/module_cache/MathHelpers; print `value={MathHelpers.choose [|3, 3|]}\n`; ()
YLC
  build/ylc --base "$PWD" --debug-cache "$d/demo.ylc"
  build/ylc --base "$PWD" --debug-cache "$d/demo.ylc"
  build/ylc --base "$PWD" --exe -O3 -o "$d/plain" "$d/demo.ylc"
  "$d/plain"
  make -j4 runtime-lto
  build/ylc --base "$PWD" --exe --lto -O3 -o "$d/lto" "$d/demo.ylc"
  "$d/lto"
)
```

All four runs print `value=3`. Both Math and MathHelpers should report
`miss … parse=1 infer=1 mir=1 native=1 decode=1` on the first run and
`hit … parse=0 infer=0 mir=0 native=0 decode=1` on the second.
Use `--dump-mir`, `--dump-ir-pre` or `--dump-ir` separately to inspect the
source pipeline. The IR dumps precede the final native link and cannot show
LTO's output. Inspect the linked executable with `llvm-objdump -d` for that.
