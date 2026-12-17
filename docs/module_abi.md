# Optional native module ABI

`lang/llvm/module_abi.h` adapts a decoded unit to LLVM. The optional [module loader](module_loader.md) now calls it. ABI version 1 uses **module-owned globals**, never caller storage
slots. Math objects now use the [production object adapter](module_objects.md);
nested MathHelpers/Math artifacts now link independently.

## Symbols and storage

A symbol contains its kind, hex-encoded module identity, hex-encoded artifact
revision, and hex-encoded local function ID or global name. Components are
separated, so punctuation cannot create collisions. No truncated hash or process
address appears in the name. The caller supplies the revision; it must cover the
complete typed artifact, dependencies, target and compiler/runtime ABI settings.
The adapter does not compute or verify that fingerprint.

The owner defines zero-initialized, mutable globals with external linkage.
Importers declare those same globals. Both lower decoded global operations with
slot -1, then rename the LLVM values and their uses. Unrelated caller globals
continue using the existing `global_storage_array` ABI. Native externs retain
their runtime names; `rrand` remains Math-owned function-value storage initialized
from `rand_double_range`.

Owned function names use stable local IDs. Exported functions, the initializer,
and concrete helpers referenced by portable generic templates are externally
visible. Other concrete helpers remain internal. Template references include
function values, closure implementations and call/coroutine metadata.
Caller-demanded specializations and helpers are internal to the caller object;
their names include the owner revision, caller entry identity and local ID.

Different revisions coexist. The adapter neither replaces old symbols nor
reclaims code, closures, globals or heap values. Their lifetime remains the JIT
owner's responsibility.

## Lowering API

1. Decode a canonical unit. Keep `MirDecoded` alive throughout specialization
   and lowering; `MirNative` borrows it.
2. Call `mir_native_create(decoded, revision, &native)`.
3. An owner with no `$top` receives a synthetic void wrapper and MIR passes.
   An importer builds its `$top` caller and specializations and runs MIR passes
   before lowering. Canonical owner production must precede caller scheme
   mutation, or use a separate decode as the tests do.
4. Call `mir_native_lower(native, role, empty_module, builder, entry)`.
   `MIR_NATIVE_OWNER` emits owned bodies and storage. `MIR_NATIVE_IMPORT` omits
   owned bodies while retaining their declarations; it restores all MIR bodies
   afterward. Both retain new caller bodies. `entry` must be unique in the JIT.
5. `mir_native_bind(native, program)` binds a caller program seeded with the
   decoded unit. It checks that owned function pointers retain their destination IDs;
   both graphs remain borrowed. The codec resolves foreign units before binding.
6. Use `mir_native_symbol(native, ref)` to retrieve a borrowed symbol name.
   Copy names needed after `mir_native_free`. Emit/link objects separately.

Lowering requires an empty LLVM module. Importers require a nonempty `$top`. On failure discard
that LLVM module. Calls on the same decoded program must be serialized. Decoded
module-global slots must remain -1; the adapter does not remap a source program.
`mir_native_graph` supplies revision mappings for hydrated dependencies. Lowering
checks those mappings, names all graph functions before LLVM declaration creation,
and emits only the selected owner. Missing dependencies are rejected.

This is a narrow decoded-unit split. The [object adapter](module_objects.md)
optimizes partitions, builds identity descriptors and recovers failed fresh-JIT
batches. The adapters do not reconstruct foreign import bindings or publish cache files.
The graph loader seeds its decoded graph and binds the caller program explicitly.

## Explicit session ownership

Create one `MirNativeSession` per JIT lifetime. Link all objects first, resolve
initializer addresses, then register each initializer under its versioned symbol
with ordered dependency keys. `mir_native_init(session, key)` validates the full
graph before execution, rejects missing dependencies/cycles, and runs each
registered initializer once, in dependency order. Duplicate registration is
idempotent only when the address and dependency list match. Different revision
keys have distinct initialization state.

The session owner must serialize calls and finish registration before execution.
The graph loader uses reentrant import-site dispatch only after graph validation;
each running initializer is already marked done before its callback runs. Initializers return void and must complete normally;
there is no rollback for runtime effects or exceptions. Freeing the registry does
not unload code or destroy storage. Creating another registry for a live JIT is
not a fresh session: it would permit rerunning initializers against existing state.

The graph loader shares one revision key across repeated import/open sites and
calls this registry from their wrappers. The loader now covers two-parent diamonds and dispatches at import sites.

## Evidence

`make test_module_abi` uses `test_mir_codec` to produce canonical Math in a
separate process. Two exec consumers change directory to `/tmp`, decode without
Math source, and emit owner/caller objects. Each consumer then links the **same
owner object bytes** into two fresh ORC JITs. Tests check:

- Two independent callers with one versus five preceding legacy global slots.
- Shared PI mutation, `rrand`, concrete recursive `ilog10`, and separate Double
  clamp specializations without duplicate symbols.
- Independent Int/Double shuffle, normalize and counted callback caller objects.
- Fresh zero state per JIT/process; explicit initialization; repeated init calls
  preserve subsequent mutation.
- Stable names for the same revision; distinct storage/code names for a changed
  revision; old callers keep using old state after the new initializer runs.
- Private owner helpers; exported helpers referenced through closure/coroutine
  metadata; explicit foreign-dependency and missing-entry rejection.
- Repeated registration, ordered diamond initialization, missing dependencies,
  conflicting registrations and cycles in the session registry.

These are native ABI and registry tests. The graph loader now tests repeated
imports, import/open aliases and independent hits. Foreign-module diamonds now use destination resolution in the graph loader.
REPL replacement still requires live-session lifetime support.

Validation also passed `test_mir_unit`, `test_mir_codec`, MIR function/operand
metadata, Math import, nested generics and whole-script cache regressions.
`test_mir_pipeline` currently crashes during `LLVMOrcDisposeLLJIT` on its first
`perceus_pipeline.ylc` fixture. A temporary binary using HEAD's `mir_core.c`
reproduces the crash; that excludes the recent `mir_core.c` delta as a necessary
trigger, not every prior change. The emitted entry returns an aggregate while
`execute_module_top` calls it as `void(void)`, a suspected ABI mismatch requiring
separate investigation. Native module tests use a void owner wrapper and call
Double caller entries with their declared return type.

The graph loader registers initializers without eager dependency traversal. Its
prevalidated graph and per-revision import-site bridge preserve parent effects
before nested imports. The registry's eager dependency API remains available for
clients whose initialization contract requires that ordering.
