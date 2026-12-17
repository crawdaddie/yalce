# Optional native object adapter

`lang/llvm/module_object.h` compiles hydrated graph partitions into independent
owner/caller objects. The optional [module loader](module_loader.md) now uses it;
cache diagnostics belong to that loader. The graph loader now supplies foreign hydration and dependency revision mappings.

## Build and ownership

1. Supply `MirObjectConfig`: target triple, CPU, features, exact data layout,
   LLVM pass pipeline, codegen level, relocation and code model. Empty CPU/features
   explicitly request target defaults; all other strings must be nonempty.
   `mir_object_target` copies settings and checks layout against the target machine.
   It initializes the native target; other targets must already be registered.
2. Decode canonical typed MIR and create `MirNative` with a revision covering the
   artifact and native settings. Keep the decode alive while native lowering runs.
   Owner compilation creates a void `$top` and runs MIR passes when `$top` is absent.
   Importers construct their caller/specializations and run MIR passes first.
3. `mir_object_compile(target, native, role, entry, &object)` creates a private LLVM
   context/module, sets the final target/layout before lowering, runs the
   requested pipeline and emits. Automatic IR verification is disabled.
   Every temporary LLVM resource is released on success or failure. Generic
   bodies remain in MIR; owner code/storage and caller specializations follow the
   [module ABI](module_abi.md).
4. `mir_object_bytes(object, &length)` borrows bytes until `mir_object_free`.
   The object survives destruction of native/decode/target handles. Symbol names
   still come from `mir_native_symbol`; copy them before freeing that handle.
   `mir_object_target_free` releases target resources.

`mir_object_emit` also accepts an existing LLVM module. It rejects conflicting
triple/layout, optimizes a clone and leaves the input module/context untouched.
It is intended for partitions already lowered with the correct layout; it cannot
repair layout-dependent constants created under another target.

`mir_object_restore(target, bytes, length, &object)` copies bytes and validates the
native binary format. Its caller must first validate the manifest/settings and
then link required roots before executing code. The loader does both.

All fallible APIs return caller-owned `LLVMErrorRef`; consume with
`LLVMGetErrorMessage`/`LLVMDisposeErrorMessage` or `LLVMConsumeError`. Constructor
failures leave output handles NULL. LLVM optimization diagnostics propagate.
No global compiler flags or default codegen behavior change. Calls touching a
shared decoded graph or target machine must be serialized.

## Identity

`mir_object_settings` returns a borrowed, deterministic length-prefixed descriptor
covering object/module/codec ABI versions, LLVM version, triple, CPU, features,
layout, pipeline, codegen level, relocation and code model.

`mir_object_key` combines that descriptor with supplied canonical typed-unit,
specialization/dependency, compiler-build and runtime-ABI fingerprints, entry and
partition role. It returns a malloc-owned descriptor, not a hash or filename.
Length prefixes avoid delimiter collisions. The loader must compute authentic
fingerprints (including plugin dependencies), hash this descriptor if desired,
and pair MIR/object bytes using manifest checksums. This adapter does not infer
source dependencies, verify supplied fingerprints, choose revisions, read cached
objects or publish manifests. Changing any supplied identity/settings changes the
key; build/runtime fingerprints must cover behavior beyond LLVM's version string.

## Linking and recovery

`mir_object_link` accepts a target, object array and required root symbols. It
requires matching settings, creates a fresh host JIT, installs a process-symbol
resolver, submits copies of every object, then resolves all roots. Pass an entry
or initializer from each required partition so materialization validates its
references. It returns the JIT only after success; it never runs initializers.

Missing symbols, duplicate definitions and other failures destroy the unpublished
JIT. Input object bytes remain reusable. Disposal errors are returned alongside
the original error. This is a transaction for a **fresh** JIT only; it cannot roll
back side effects or extend/recover an existing live REPL namespace. External
libraries must already be loaded into the process. Exact settings matching is
conservative: objects with different optimization pipelines are rejected too.

Resolve initializers in the returned JIT and register them with the explicit
`MirNativeSession` registry. Link before initialization; retain the JIT while
closures or other code references remain live. The graph loader handles aliases and ordered transitive imports. Existing-session
submission and revision lifetimes remain open.

## Evidence and remaining gate

`make test_module_abi` now uses this production API for optimized Math owner and
two distinct caller layouts plus separate array/arithmetic/callback callers. It
checks private caller definitions, owner declarations,
module storage, reused bytes, distinct caller layouts and revisions, fresh state,
explicit initialization, Int/Double shuffle, normalize, counted callbacks and
concrete/generic execution in separate processes.
Additional tests cover bad optimization pipelines, retry after failure, target
and layout mismatch, identity changes, missing dependencies/roots and duplicate
symbols. A failed batch returns no JIT; the same bytes subsequently link and run.

The Math-only nested fixture now exercises independent MathHelpers and Math
objects. The Math/Arrays/Lists fixture still uses source/whole-script fallback
because its AST-backed exports are unsupported. Measurement of lost cross-module
optimization remains open. These tests
establish object compilation, not an artifact-cache hit.

Validation also passed `test_mir_unit`, `test_mir_codec`, MIR function/operand
metadata, Math import, nested generics and whole-script cache/REPL regressions.
The previously reported broad `test_mir_pipeline` teardown failure was not
investigated here; see [ABI validation limits](module_abi.md).
