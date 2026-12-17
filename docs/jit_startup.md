# JIT startup, object caching and lazy compilation

Caching is enabled by default. Eligible imports reuse typed MIR and objects;
other standalone or initial interactive scripts can reuse whole-script objects.
Use `--no-cache` to disable both, and `--debug-cache` for cache diagnostics.
Prompt imports reuse module bundles. Prompt-demanded specializations stay in
session memory; they are not written to the whole-script cache. See
[interactive lifetime](module_loader.md#interactive-lifetime). Remaining work follows below.

Keep `-O3` and start with a disk cache for a single script. Cache
the native object ORC produces for the entire compilation unit, including
the specializations its callers requested. Then measure what remains slow
on a cache miss before introducing lazy compilation.

## Where startup time goes

The audio editor took about 585 ms to present its first empty frame with
`ylc -O3 examples/audio_edit/editor.ylc`. These are rounded local medians
from eight instrumented runs with LLVM 21.1.8, a warm filesystem cache,
one pinned CPU and the headless editor test driver.

| Stage | Time |
|---|---:|
| Process launch through LLVM IR generation | 37 ms |
| LLVM optimization passes | 248 ms |
| ORC entry lookup, including code generation and linking | 295 ms |

A hit skips optimization and machine-code generation. It still pays for
hashing, reading, relocation, symbol resolution and initialization.
**40–60 ms to first frame is a target**, pending a working cache.

## Cache after specialization

Suppose a library exports a generic `map`. One script calls it on integers.
Another calls it on strings. A native object keyed only by the library source
cannot anticipate both callers. Even identical type signatures can require
different code when a captured value's layout or a called function changes.

Keep the generic definition available to [MIR specialization](../lang/mir/mir.c).
Let the caller determine the concrete functions. Hash the resulting LLVM
module immediately before `module_passes` in
[compile_source](../lang/backend_llvm/orc.c).

```text
source + imports → type checking → MIR + specializations → LLVM IR
                                                             |
                                                       compute key
                                                       /         \
                                                    hit           miss
                                                     |             |
                                               read object    optimize IR
                                                     |             |
                                                     |        compile object
                                                     |        save a copy
                                                      \           /
                                                   ORC link + lookup
                                                           |
                                                    run entry point
```

Changing the caller from integers to strings changes the IR and yields a
miss. Editing a comment can still hit if the IR stays identical. The initial
tradeoff is coarse invalidation. Changing one command may recompile the
entire editor.

## First implementation

1. **Limit eligibility.** Cache one standalone or initial interactive script.
   Bypass caching for later REPL transactions, multiple scripts, tests, debug builds,
   IR dumps and `--emit-obj`. Preserve requested IR verification.
2. **Build the key.** Serialize the pre-optimization module with
   `LLVMWriteBitcodeToMemoryBuffer`. Hash the bytes together with a cache
   format version, YLC and LLVM build identities, runtime ABI, optimization
   pipeline, target triple, data layout, actual JIT CPU features and codegen
   settings. Include identities of native libraries and compiler plugins
   that affect generated code. Bypass caching when these cannot be identified.
3. **On a miss**, keep the normal IR path. Install an object transform
   with `LLVMOrcLLJITGetObjTransformLayer` and
   `LLVMOrcObjectTransformLayerSetTransform`. Copy the matching relocatable
   object before linking. Leave ORC's buffer intact. Scope capture to this
   module and publish only after successful entry lookup, before calling
   the script. The editor can exit from inside its entry point.
4. **On a hit**, skip `module_passes` and submit the object with
   `LLVMOrcLLJITAddObjectFile`. Release the unused IR and context.
   Share entry lookup and invocation with the existing IR path in
   `execute_module_top`. Keep the same entry name and global slot layout.
5. **Treat cached code as executable.** Use a private, user-owned directory
   under `$XDG_CACHE_HOME/ylc` or `~/.cache/ylc`. Verify the key, size and
   checksum before submitting an object. Write a temporary file and rename
   it atomically. Ignore unreadable or corrupt entries. If linking fails,
   discard the failed JIT state before retrying compilation once.

The existing `--emit-obj` path changes linkage, global storage and the entry
symbol. Capture the JIT's own object to preserve its conventions.

### What must run every time

- Keep imports, [library loading](../lang/llvm/lowering.c) and compiler
  hooks active during lowering. This also accounts for generated audio IR.
- Resolve external symbols in the current process. Reject modules that
  embed process addresses. Audit plugin-generated IR as well as YLC output.
- Execute top-level effects exactly once. Recreate mutable globals, closure
  environments, audio nodes and device handles on every launch.

Two independent editor launches produced identical bitcode after assembling
their `--dump-ir-pre` output. Verify the actual in-memory key across processes
before relying on that observation. Stable bytes alone do not prove that
an object is safe to reuse.

## Reduce work on a cache miss

### 1. Omit unreachable definitions

Start from the entry point, required initializers, exports and callbacks
passed to native code. Follow direct calls, closure bodies, drop functions
and references stored in tables. Conservatively retain possible indirect
targets. Skip lowering unused private definitions after type checking.

This helps imported libraries. The editor registers commands at startup,
so a command such as `:chop` remains reachable even if nobody calls it.

### 2. Defer reachable but infrequent work

Give each deferred command a stable callable stub. Register that address
at startup. On first invocation, materialize its implementation and update
the stub. Group mutually recursive functions together.

Partition **before** running LLVM optimization to defer both expensive
stages. Switching to ORC lazy code generation after optimizing the entire
module still pays the full pass cost. Prototype ORC compile-on-demand with
the existing C boundary isolated from any required C++ adapter.

Keep the window, first frame and input dispatch eager. Measure the first
command after launch. A faster window can hide a noticeable first-use stall.
If deferring MIR lowering itself, retain the necessary definitions beyond
the current MIR arena's destruction.

### 3. Prepare audio outside the callback

Follow the [lazy synth design](lazy_synth_compilation.md). Prepare the
selected mono or stereo voice on a control thread before playback.
Materialize its entire callback dependency graph before publishing the node.
Never compile, access the disk cache or wait for a compiler on the audio thread.

### 4. Reuse individual specializations only if needed

If small edits cause frequent whole-script misses, cache partitions by
their generated IR and dependency identities. Retain generic definitions
for future callers. A later REPL input can request a new specialization
without invalidating earlier live code. Preserve symbol versions and
captured environments across [REPL transactions](repl_jit_transactions.md).

## Acceptance checks

- Compare fresh processes with caching disabled, an empty cache and a warm
  cache. Record first frame, first command, first playback and cache size.
  Verify that a hit runs neither LLVM optimization nor machine-code generation.
- Change a caller's concrete type, an imported function body, a plugin,
  CPU features and optimization flags. Check each resulting key and output.
- Repeat with different audio paths. Verify fresh arguments and state,
  identical playback samples and exactly one execution of top-level effects.
- Exercise concurrent writers, interrupted writes, corrupt entries and a
  read-only cache. The script must still work without a usable cache.
- Before enabling lazy compilation, test callbacks, recursive functions,
  closure drops and unloaded commands. Check audio deadlines during first use.

Whole-script diagnostics identify both source and object:
`cache hit caller.ylc: /…/ylc/jit/<key>.o`. These events describe the caller's
whole-script artifact; `module-cache hit <module-path>` identifies an independent
imported-module bundle. Audio modules now use the latter when their declared
plugin and typed interface are supported; see [audio bundles](audio_module_cache.md).
