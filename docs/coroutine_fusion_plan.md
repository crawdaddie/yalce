# MIR coroutine fusion plan

Add a MIR-to-MIR pass before ownership inference, escape analysis, and Perceus.
Start with exclusive producer-to-map edges; extend to loop, then zip. Emit
ordinary MIR and reuse LLVM coroutine lowering. A separate sequence IR is not
needed for this first implementation.

## Current lowering

The active ORC path calls `mir_build_program`, `mir_run_passes`, then `lower_mir`
in [orc.c](../lang/backend_llvm/orc.c). The pass sequence in
[mir.c](../lang/mir/mir.c), `mir_run_passes`, currently resolves named fields,
infers parameter uses, runs escape analysis, then optionally inserts Perceus
operations. There is no coroutine fusion pass there.

[mir_core.c](../lang/mir/mir_core.c) generates coroutine functions for `iter`,
`cor_map`, `cor_loop`, and `cor_zip`. Their constructors are ordinary
`MIR_CORO_NEW` instructions. Their bodies use `MIR_CORO_NEXT`, branches, yields,
and `MIR_TERM_CORO_DONE`.

For [coroutine_pipeline.ylc](../test/mir_scripts/coroutine_pipeline.ylc):

```text
coroutine_map_loop
  list -> iter frame -> map frame -> loop frame -> caller

coroutine_zip_loop
  source a frame --+
                   +-> zip frame -> loop frame -> caller
  source b frame --+
```

Map resumes its input, checks `Some`, applies its mapper, and yields. Loop
resumes its input, yields its values, and resets it on `None`. Zip resumes left
first; it resumes right only if left yielded. If right finishes, the left value
has already been consumed. Either exhausted input ends zip.

Two existing optimizations matter:

- `MirCorLoopHandler` recognizes direct `cor_loop (iter array)` syntax and emits
  one array-loop coroutine. A map between those operations defeats that match.
- `mir_yield_expr` turns a recursive self-yield into `MIR_TERM_CORO_RESTART`.
  Yielding another coroutine instead generates a resume loop.

The AST backend's `fuse_cor_maps` in
[coroutine_extensions.c](../lang/backend_llvm/coroutines/coroutine_extensions.c)
composes adjacent maps. It is not a pass in the active MIR path.

## What reaches LLVM

[lowering.c](../lang/llvm/lowering.c) implements the translation:

- `lower_mir_coro_new` calls the constructor and attaches a reset callback and
  captured-argument record.
- `lower_mir_function_body` creates the promise, allocates a frame, calls
  `llvm.coro.begin`, and emits the initial suspension.
- Yield stores the output in the promise and emits `coro.save`/`coro.suspend`.
  Done marks completion and emits a final suspension.
- `MIR_CORO_NEXT` uses `codegen_handle_resume` in
  [coroutines.c](../lang/backend_llvm/coroutines/coroutines.c): completion tests,
  resume, promise load, and `Option` construction.
- `MIR_CORO_RESET` invokes a stored callback. The callback reconstructs the
  coroutine and recursively resets coroutine-valued constructor arguments.
  It is not merely an instruction-pointer rewind.
- `MIR_TERM_CORO_RESTART` updates parameter slots and branches within the
  existing coroutine. It differs from handle reset.

The constructor emits `LLVMBuildArrayMalloc` regardless of the caller's MIR
escape annotation. Reset records also use `LLVMBuildMalloc`. Therefore the
fixture's `ea stack` annotations do **not** establish allocation-free execution.

The existing binary's optimized dump still contains separate iterator, map,
and loop frames and reset-record allocations in `coroutine_map_loop`.
LLVM inlines some resume code, but this example is not reduced to one frame.
This is structural evidence, not a measured speedup opportunity.

LLVM's CoroSplit creates resume/destroy functions; CoroElide can remove heap
allocation and turn resume/destroy operations into direct calls. Those are
useful optimizations, but do not promise pipeline fusion. YLC should expose one
coroutine before LLVM splitting when it can prove that transformation safe.
[LLVM coroutine documentation](https://llvm.org/docs/Coroutines.html#coroutine-transformation-passes).

## MIR and LLVM side by side

These excerpts use `coroutine_map_loop`: `[1, 2, 3] |> iter |> cor_map
(fn d -> d + 10) |> cor_loop`. Current shapes follow the checked-in
[MIR](../test/mir_artifacts/coroutine_map_loop.mir) and
[LLVM](../test/mir_artifacts/coroutine_pipeline.ll) artifacts. Names are shortened;
setup, cleanup, RC operations, and some branches are omitted. These are
explanatory sketches, not compilable IR. Fused shapes are proposed output.

### Construction

Each MIR constructor becomes a constructor call plus reset-record setup. The
frame allocation occurs inside the called constructor.

```text
CURRENT MIR                         | CURRENT LLVM BEFORE OPTIMIZATION
------------------------------------+-------------------------------------------
%a = coro.new iter(%xs)             | %a = call ptr @iter(ptr %size_a, ptr %xs)
                                    | %args_a = call ptr @malloc(...)
                                    | ; save constructor, xs, reset callback
%b = coro.new map(%f, %a)           | %b = call ptr @map(ptr %size_b,
                                    |                    ptr %f, ptr %a)
                                    | %args_b = call ptr @malloc(...)
                                    | ; save constructor, f, a, reset callback
%c = coro.new loop(%b)              | %c = call ptr @loop(ptr %size_c, ptr %b)
                                    | %args_c = call ptr @malloc(...)
                                    | ; save constructor, b, reset callback
```

Full fusion replaces the adapter chain with one constructor. The existing
backend can lower that constructor without a new coroutine ABI.

```text
PROPOSED FUSED MIR                  | EXPECTED LLVM BEFORE OPTIMIZATION
------------------------------------+-------------------------------------------
%c = coro.new fused(%xs, %f)        | %c = call ptr @fused(ptr %size,
                                    |                      ptr %xs, ptr %f)
                                    | %args = call ptr @malloc(...)
                                    | ; save xs, f, and outer reset callback
                                    |
; one coroutine body                | ; inside @fused:
                                    | %frame = call ptr @malloc(...)
                                    | %h = call ptr @llvm.coro.begin(...)
```

Why preferable: the intermediate handles, their frames, and their reset records
are absent before LLVM optimization. The remaining coroutine still allocates
under current lowering; fusion alone does not make it allocation-free. Source
list storage and mapper captures remain necessary.

### Producing a value

Today, the map wrapper resumes the iterator and then suspends itself. The loop
wrapper repeats the same protocol around the map.

```text
CURRENT MAP MIR                     | CURRENT MAP LLVM BEFORE OPTIMIZATION
------------------------------------+-------------------------------------------
check:                              | ; check source completion first
  %n = coro.next %source            | call void @llvm.coro.resume(ptr %source)
                                    | %done = call i1 @llvm.coro.done(ptr %source)
                                    | ; if done: None; else load source promise
                                    | ; merge into { tag, value } Option
  cond is_some(%n), value, done     | br i1 %is_some, label %value, label %done
value:                              | value:
  %v = payload(%n)                  |   %v = extractvalue { i8, i32 } %n, 1
  %y = call %f(%v)                  |   %y = call i32 %f(i32 %v)
  yield %y, resume                  |   store i32 %y, ptr %yield_ptr
                                    |   %save = call token @llvm.coro.save(ptr %h)
                                    |   %s = call i8 @llvm.coro.suspend(
                                    |                         token %save, i1 false)
resume:                             |   ; switch: resume, cleanup, or return
  br check                          | resume: br label %check
```

After absorbing iterator, map, and loop, the body reads the list directly and
suspends only when the caller receives a mapped value. The sketch below assumes
a nonempty list; empty-source semantics remain a prerequisite for the loop rule.
`head`, `tail`, and `empty` abbreviate existing MIR extraction and tests.

```text
PROPOSED FUSED MIR                  | EXPECTED LLVM BEFORE OPTIMIZATION
------------------------------------+-------------------------------------------
entry: br check                     | entry: br label %check
check:                              | check:
  %cur = phi [entry: %xs,           |   %cur = phi ptr [ %xs, %entry ],
              resume: %tail,        |                  [ %tail, %resume ],
              reset: %xs]           |                  [ %xs, %reset ]
  cond empty(%cur), reset, value    |   %empty = icmp eq ptr %cur, null
                                    |   br i1 %empty, label %reset, label %value
value:                              | value:
  %v = head(%cur)                   |   %v = load i32, ptr %head_ptr
  %tail = tail(%cur)                |   %tail = load ptr, ptr %tail_ptr
  %y = call %f(%v)                  |   %y = call i32 %f(i32 %v)
  yield %y, resume                  |   store i32 %y, ptr %yield_ptr
                                    |   %save = call token @llvm.coro.save(ptr %h)
                                    |   %s = call i8 @llvm.coro.suspend(
                                    |                         token %save, i1 false)
resume: br check                    |   ; resume continues at %resume
reset: br check                     | reset: br label %check
```

Why preferable: no internal `coro.next`, source-promise load, intermediate
`Option`, or adapter suspension separates the list read from the mapper.
The caller still receives `Option` through the public resume API. LLVM can
inline the known mapper to `add i32 %v, 10`; fusion does not require that
inlining to remove the coroutine boundaries. `Option` here is an SSA aggregate,
not necessarily a heap allocation.

At cycle end, the current loop lowers `coro.reset %map` to an indirect reset
callback, which resets the iterator and reconstructs the map. The fused list
body instead selects the original head on its backedge. This removes internal
reconstruction, provided capture lifetimes and reset effects are preserved.
External reset of the final handle remains supported by its reset callback.

### After LLVM coroutine splitting

The distinction survives beyond the intrinsic-based representation:

```text
CURRENT OPTIMIZED SHAPE             | PROPOSED FUSED SHAPE
------------------------------------+-------------------------------------------
iterator frame: cursor, promise     | fused frame: initial head, cursor,
map frame: source, mapper, promise  |              mapper, promise, resume state
loop frame: source, promise         |
                                    |
loop.resume                         | fused.resume
  -> map.resume                     |   -> read item
       -> iter.resume               |   -> map item
       <- iterator promise          |   -> store outward promise
       -> map item                  |   -> suspend to caller
       <- map promise               |
  <- loop promise                   |
```

This describes logical boundaries, not guaranteed machine calls: LLVM already
inlines some resume paths. Fusion removes the separate state and communication
requirements even when inlining alone leaves them intact. It may also increase
individual function size; benchmark code size and compile time alongside runtime.

### Zip and loop

For the fixture's literal producers, a fused machine must still produce
`(1, 10.)`, `(2, 20.)`, then `(1, 10.)`. It must not advance right to `30.` after
left finishes.

```text
CURRENT MIR                         | PROPOSED FUSED MIR CONTROL FLOW
------------------------------------+-------------------------------------------
%a = coro.new source_a()            | %x = coro.new fused_zip_loop()
%b = coro.new source_b()            |
%z = coro.new zip(%a, %b)           | step_left:
%x = coro.new loop(%z)              |   run left until yield or done
                                    |   done -> reset_both
; zip body                          |   yielded -> hold left value; step_right
%l = coro.next %a                   | step_right:
cond some(%l), right, done          |   run right until yield or done
right:                              |   done -> reset_both
%r = coro.next %b                   |   yielded -> yield pair; step_left
cond some(%r), pair, done           | reset_both:
pair: yield (payloads), next        |   restore both initial states; step_left
```

Current LLVM lowers both internal resumes through completion checks and
promises. The proposed LLVM body uses local branches and saved source
continuations, with an outward promise store and suspension for each pair.
It removes internal coroutine protocols, not the two sources' logical state.
The left value must survive while right advances. Reversing the inputs or
checking right early would change effects and consumption.

## Discovering pipeline boundaries

The initial `mir_coro_fusion` pass now runs after field resolution and before
ownership inference. With `--dump-mir`, it prints candidate constructor edges
and both connected function bodies to stderr, before ownership passes.
Diagnostic function headers begin with `# fn` to distinguish them from the
normal MIR dump. It recognizes
same-block inputs to tagged adapters, including both zip inputs, and resolves
direct or specialized constructors. It does not rewrite MIR or check exclusive
uses, aliasing, effects, or reset safety. The discovery design below remains
the next step.

Discover the graph from MIR definitions and uses, not source syntax, adjacency,
or generated function names.

`MirFunction.metadata` now groups independent function properties:
`coro_op` identifies generated adapters; `skip_rc_markers` retains the existing
RC-lowering policy. `MirCoroOp`, defined beside the builtin lowering in
[mir_core.h](../lang/mir/mir_core.h), distinguishes list/array iterators, the array-loop
specialization, map, map-opt, loop, repeat, and zip. Ordinary functions and user
coroutines default to `MIR_CORO_OP_NONE`. Builders set the tags; specialization
copies the whole metadata structure. Dumps expose tags such as `@coro(map)`.

The discovery pass can use these tags to identify adapter source-operand slots
without parsing names such as `$builtin.cor_map.4`. Resolve constructors through
`fn_ref` and specialization metadata. Unknown indirect targets remain opaque.
Tags identify operations; they do not prove purity or eligibility for fusion.

For each function:

1. Build definition and use indexes, including terminator operands. Reuse
   `mir_instr_for_each_operand` and `mir_term_for_each_operand`.
2. Start at adapter constructors with no eligible downstream adapter. These
   are candidate output roots.
3. Walk backward through each adapter's source operand. Resolve its defining
   `MIR_CORO_NEW` and constructor function.
4. Include an upstream handle only if **its sole operand occurrence** is the
   recognized downstream source slot. Count occurrences, not just users:
   `cor_zip h h` has one user but two uses.
5. Initially require construction in the same basic block, in definition
   order. Stop at PHIs, parameters, loads, unknown calls, shared handles, and
   unknown constructors. Preserve other operand evaluations in place.
6. Track visited handles. Reject cycles and overlapping zip inputs. Select
   non-overlapping regions; do not rewrite a producer twice.

```text
%a = coro.new iter(xs)
%b = coro.new map(f, %a)
%c = coro.new loop(%b)
coro.next %c
coro.next %c

candidate: {%a, %b, %c}
inputs:    xs, f
output:    %c
removed:   %a, %b
```

Repeated resumes of `%c` are expected. Exclusivity applies to the intermediate
handles being removed, not to the public output. Likewise, returning `%c` need
not prevent fusion: one fused frame can escape. Initially support local outputs;
add returned outputs once capture lifetime tests pass.

If `%a` is also resumed, stored, returned, passed elsewhere, or captured by a
mapper, it is a boundary. A downstream region may still capture `%a` unchanged,
but cannot absorb its state. This is partial fusion, not a single machine for
the entire pipeline. If a candidate reduces no frames, leave it unchanged.

A single consuming use is insufficient: borrowed uses can also observe or
advance a coroutine. Count all uses. A handle loaded from an array cannot be
assumed exclusive merely because that loaded SSA value has one use.

Cross-block fusion can follow later with dominance and path-sensitive lifetime
checks. Interprocedural discovery is separate: `generic_iter_array_map` hides
the pipeline behind a function call unless specialization exposes its body.
Optimize within specialized bodies first; do not add a general inliner just to
find this example.

## Rewriting the region

Implement `mir_fuse_coroutines` in a dedicated `lang/mir/mir_coro_fuse.c`.
Keep discovery, legality checks, and CFG rewriting inside the MIR layer.

Proposed ordering:

```text
build and specialize MIR
  -> resolve named fields
  -> fuse coroutine regions
  -> infer parameter uses
  -> escape analysis
  -> Perceus
  -> existing MIR-to-LLVM lowering
  -> LLVM optimization and coroutine splitting
```

The first rewrite need not use ownership summaries: explicit use restrictions
provide its exclusivity proof. If later rules depend on inferred summaries,
compute them before fusion and recompute them afterward. Never reuse stale
escape or RC results.

Clone into a new coroutine function; do not mutate a shared constructor body.
Replace the region's output constructor and remove only absorbed handle
constructions. Keep source and mapper expression evaluation in its original
order, once. Remap block IDs, value IDs, PHI edges, yield continuations, types,
origins, and operand metadata. Reuse MIR builders and operand rewriting helpers;
the specialization cloning code in `mir.c` is a reference, not a ready-made
coroutine inliner.

### First rule: producer and map

For an exclusive, known producer, clone its CFG. Replace each scalar yield of
`v` with `mapped = call mapper(v)` followed by `yield mapped`, retaining the
producer's continuation. Its done edge remains done. No internal resume or
intermediate `Option` is needed.

This absorbs an iterator or a simple user coroutine into its mapper. Repeated
application handles map chains. Start with scalar yields and simple captures;
leave nested coroutine resumes and recursive restarts unsupported until their
lifetime and continuation handling is tested.

An opaque source can support map-map composition later, but still requires the
source's separate frame. Keep that distinction visible in tests.

### Second rule: absorb loop

Replace producer completion with reinitialization and a backedge, keeping only
outward yields as suspension points. Retain initial inputs separately from
mutable cursor/state values. A list needs its original head; an array needs its
original input and a reset index. Constructor arguments are evaluated once;
body effects rerun on each cycle, as with reconstruction today.

Do not equate this blindly with `coro.restart`: reset must restore initial
captures, nested sources, and ownership obligations. Managed state must be
released or retained correctly at the cycle boundary.

Empty inputs need a semantic decision before this rule ships. The generic loop
wrapper retries after reset without yielding, whereas the direct array-loop
specialization finishes for an empty array. Fusion must not silently choose a
new behavior. Test both paths and resolve that discrepancy separately.

### Third rule: absorb zip

Zip requires a continuation for each source and temporary storage for the left
value while right advances. Keep left-before-right execution and terminate on
either input. An enclosing loop resets both sources, including an unexhausted
right source when left finishes first.

One frame may still contain two logical cursors. Avoid enumerating the Cartesian
product of all source states. Begin with known iterator pairs; arbitrary user
coroutines require explicit continuation composition. Do not model zip as
ordinary function inlining or swap its inputs for efficiency.

## Correctness boundaries

Fusion must preserve laziness, effect order, mapper call count, completion,
reset, shared-handle behavior, and destruction of captured values. Purity is
not a safe default: callbacks can call externs or mutate state.

The existing [deforestation proposal](deforestation-design.md) remains useful
background, but its assumptions need narrowing: `cor_loop` is a repeating
adapter, not a terminal fold; LLVM elision does not guarantee fusion; moving a
filter across a map can duplicate mapper effects and computation.

Ordinary single-use checks also miss reset's backend-created references.
Absorbing a stage must preserve the logical initial-state capture that its
reset record represented. Audit normal completion, partial consumption,
external reset, and final destruction together. Do not ship scalar success
cases as evidence that managed captures are safe.

## Implementation plan and checks

1. **Establish the baseline.** Make the full fixture run reliably; add executable
   assertions, since its trailing `0` does not invoke its Boolean functions.
   Capture MIR, pre-optimization LLVM, and optimized LLVM. Keep generic
   specialization failures separate from fusion.
2. **Add metadata and discovery.** Tag generated functions and propagate tags
   through specialization. Test regions and rejection reasons without rewriting.
   Cover aliases, array-stored handles, independent resumes/resets, PHIs, and
   overlapping zip inputs.
3. **Implement producer-map fusion.** Require one fewer constructor, no internal
   resume between fused stages, equivalent values/effects, and valid LLVM at
   `-O0` and `-O3`. Add returned handles and managed captures only with lifetime
   checks. Preserve fallback lowering for rejected regions.
4. **Add loop, then zip.** Specify empty-source behavior first. Test unequal
   lengths in both directions, repeated cycles, side-effecting callbacks, early
   abandonment, and captured arrays/lists. Check Perceus duplication/drop
   behavior and sanitizers where supported.
5. **Measure and enable.** Compare against an unfused baseline and a handwritten
   fused coroutine. Use runtime inputs and consume outputs to prevent constant
   folding. Measure construction, steady-state resumes, cycle boundaries,
   allocations, generated code size, and compile time separately. No speedup
   target is justified yet.

Implementation reaches `mir.h`, wrapper builders in `mir_core.c`, specialization
cloning and `mir_run_passes` in `mir.c`, and the new pass. The root Makefile
already includes MIR C sources through its wildcard. LLVM ABI changes are not
required for the first rule.

Update [test_mir_pipeline.sh](../test/test_mir_pipeline.sh): it currently asserts
separate iter/map/loop constructors and separate zip/loop constructors. Retain
those expectations for explicit fallback cases; add fused-shape expectations
for eligible cases. Regenerate affected artifacts, including ownership output,
only after semantic tests pass. Extend
[test_mir_operand_metadata.c](../test/test_mir_operand_metadata.c) if metadata or
operand traversal changes.

## Research basis

Stream fusion represents iteration as explicit state transitions and removes
intermediate structures after composition. Its treatment of zip supports using
state composition rather than relying solely on map composition.
[Coutts, Leshchinskiy, Stewart, 2007](https://www.cs.tufts.edu/~nr/cs257/archive/duncan-coutts/stream-fusion.pdf).

Staged stream fusion demonstrates why choosing and composing control structure
before low-level optimization can avoid dependence on optimizer heuristics.
For YLC, the corresponding recommendation is a small MIR pass, not adoption of
a staging framework or claims of the paper's performance results.
[Kiselyov et al., Stream Fusion, to Completeness](https://arxiv.org/abs/1612.06668).

## Validation record

Inspected the working tree at `04c72fd8`, including existing uncommitted changes
to `mir.c`, on 2026-12-01. The initial research did not change or rebuild compiler code. The subsequent
metadata implementation adds adapter tags and specialization-copy tests;
fusion remains unimplemented.

Using the existing `build/ylc`, the full fixture produced IR but failed JIT lookup
for `generic_iter_array_restart` and
`generic_iter_array_map.Array_Double.Coroutine_Double`, then exited with a
segmentation fault. Dumps from that invocation are diagnostic evidence, not a
successful end-to-end run.

An isolated temporary script explicitly invoked `coroutine_map_loop`,
`coroutine_map_double_loop`, and `coroutine_zip_loop`; all three returned true
with `--verify-ir`. No performance benchmark or full suite was run.

Reproduction commands from the repository root:

```sh
build/ylc --dump-mir test/mir_scripts/coroutine_pipeline.ylc
build/ylc --dump-ir-pre --verify-ir test/mir_scripts/coroutine_pipeline.ylc
build/ylc -O3 --dump-ir --verify-ir test/mir_scripts/coroutine_pipeline.ylc
```
