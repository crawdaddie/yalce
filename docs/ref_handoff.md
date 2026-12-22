# Implementing `Ref of T`

**Status** — design only. Use the working tree, including untracked Dynamics
files. Preserve existing array and `DynamicRef` behavior.

## Goal

Replace the one-element array idiom with a statically typed mutable cell.
Only explicit construction creates a cell. Ordinary values keep their types.
Copies of a handle share mutations. The payload type is fixed at creation.

```ocaml
open std/Refs;
let x = Ref 42;
let y = x;
y := 12;
deref x           # 12
```

```ocaml
x := "hat"                # compile error
[Ref 42, Ref "hat"]       # compile error
[erase x, erase (Ref "hat")]  # List of DynamicRef
```

Proposed API. The module name, explicit `erase` spelling and unit result for
typed assignment are design choices to confirm during implementation.

| Operation | Signature | Check |
|---|---|---|
| `Ref` | `T -> Ref of T` | Infer T once |
| `deref` | `Ref of T -> T` | Static |
| `r := v` | `Ref of T -> T -> ()` | Static, reject a mismatched RHS |
| `erase` | `Ref of T -> DynamicRef` | Attach T's ID and destructor |
| Existing `Dynamic` | `T -> DynamicRef` | Box a new value |
| Existing `d := v` | `DynamicRef -> T -> Bool` | Runtime, false leaves all aliases unchanged |
| Existing `from_dynamic` | `DynamicRef -> Option of T` | Runtime, None on mismatch |

Erasure hides T from inference. The list still has one element type.
`erase r` aliases r. Keep `Dynamic r` distinct — its payload is the typed
handle itself. No implicit boxing or erasure.

## Layout and cost

Handle sizes assume a 64-bit target and exclude backing storage.

| | One-element array | Proposed Ref | DynamicRef |
|---|---|---|---|
| Static type | `Array of T` | `Ref of T` | `DynamicRef` |
| Handle | size, offset, data | data | type ID, data, drop function |
| Bytes | 16 | 8 | 24 |
| Read | Indexed load | Direct load | ID check and load |
| Write check | Static | Static | Runtime |
| Destructor | Statically selected | Statically selected | Function pointer |
| Allocation | Stack or heap | Heap first, stack if proven local | Heap for new boxes |
| Shared mutation | Yes | Yes | Yes |

```text
Ref of Int                    Shared allocation
┌───────────┐                 ┌────────────────────────┐
│ data ─────┼────┐            │ rc                 u32 │  -8
└───────────┘    │            │ tag_or_size_class  u32 │  -4
                 ├───────────►│ value              i32 │   0
DynamicRef       │            └────────────────────────┘
┌───────────┐    │
│ type_id   │    │
│ data ─────┼────┘
│ drop_fn   │
└───────────┘
```

The pointer addresses the payload. Reuse [YlcRcHeader](../lang/runtime/ylc_stdlib.h)
and the existing allocation helpers. Preserve the one-element count used by
the array destructor. The offsets illustrate Int only. Let LLVM lay out T.

For an Int cell the payload operations reduce to

```llvm
store i32 12, ptr %x
%y = load i32, ptr %x
```

Managed payloads also need ownership operations. Typed reads and writes
should emit no dynamic type lookup.

## Implementation order

1. **Inference and syntax.** Start with an opaque `type Ref T;` in
   `std/Refs.ylc`, following [Future](../libs/asyncio/Asyncio.ylc) and
   [Dynamics](../std/Dynamics.ylc). Keep a distinct unary type constructor
   through specialization. [parse.c](../lang/parse.c) rewrites indexed
   assignment to `array_set` and every other assignment to `dynamic_set`.
   Preserve indexed assignment. Resolve the other case by receiver type
   during inference, before constraining the RHS. Keep `DynamicRef` writes
   polymorphic. Check the existing unary-star rewrite to `deref` before
   adding syntax. Keep builtin and raw pointer semantics intact.
2. **Type safety.** Treat Ref as invariant. Never generalize the payload of
   an allocated cell into independently instantiable types. Test a cell
   holding an empty list, then write lists of different element types.
   A function that creates a fresh cell per call can still be polymorphic.
3. **MIR.** Follow `MirDynamicHandler` in [mir_core.c](../lang/mir/mir_core.c).
   Preserve T for allocation, read, write and erasure. Check operand uses in
   [mir.c](../lang/mir/mir.c), managed types in
   [mir_perceus.c](../lang/mir/mir_perceus.c) and escape propagation in
   [mir_escape.c](../lang/mir/mir_escape.c). Update [mir.h](../lang/mir/mir.h),
   the dump and [codec](../lang/mir/mir_codec.c) for any new operations.
4. **LLVM.** Lower Ref to a single pointer in
   [types.c](../lang/backend_llvm/types.c). In [lowering.c](../lang/llvm/lowering.c),
   follow `lower_dynamic_box` for backing storage and typed destruction.
   Register Ref as RC-managed even when T is scalar. Check destructor
   specialization for nested cells, records and arrays.
5. **Erasure.** Reuse [dynamic_box](../lang/llvm/dynamics.c) with the existing
   payload pointer, T's interned ID and the same typed drop function.
   [type_ids.c](../lang/runtime/type_ids.c) owns IDs for the process lifetime.
   Never embed a process address in cached objects. No second payload allocation.
6. **Optional stack promotion.** Start with heap allocation. Promote only
   when all aliases stay local. Track returns, captured closures, suspended
   coroutines, stores into escaping containers and erased aliases.

## Ownership contract

| Operation | Perceus behavior |
|---|---|
| Construct | Consume the initial payload and return one owned handle |
| Copy handle | Retain the same allocation when both handles remain live |
| Read | Borrow the cell and retain managed results that can outlive a write |
| Write | Secure ownership of the new payload, swap, then drop the old payload once |
| Erase | Transfer ownership or retain if the typed alias remains live |
| Last drop | Destroy the current payload once, then free the allocation |

`:=` must mutate shared cells. Never use the uniqueness guard from
`__dynamic_rebox` for assignment. That guard protects prior pattern events
when recycling storage for a logically new value.

## Acceptance checks

- Add positive and compile-failure tests first. Cover Int versus Double,
  mixed typed lists, generic functions, and the empty-list case above.
- Retain an array read across replacement. Exercise self-assignment,
  nested refs, returning a local cell, and mutation from a delayed callback.
- Erase, write through each alias and read through the other. Reject a
  mismatched dynamic write. Drop aliases in both orders. Count allocations
  around erasure after warming the type ID cache.
- Inspect unoptimized IR for direct loads and stores. Check the optimized
  program at `-O2`. Verify cached modules, separate REPL submissions and
  native output. Confirm `gd` resolves the opaque declaration.
- Keep existing pattern scripts unchanged. A future typed `pnext` reuse path
  could carry `Ref of T` internally, check uniqueness and erase only on yield.

Run the new tests alongside these existing regressions from the repo root.

```sh
export YLC_BASE_DIR="$PWD"
make
build/ylc --verify-ir --test std/Dynamics.ylc
build/ylc --verify-ir --test test/test_scripts/36_dynamics.ylc
python3 test/test_dynamic_ids.py
python3 test/test_dynamic_reuse.py
python3 test/test_cross_module_cache.py
make test_lsp_server
```
