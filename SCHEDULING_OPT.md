# Scheduler optimization opportunities

Status after implementation. Engine O3 baseline vs current, median ns/op, CPU 2 pinned, 7 repeats.

| Workload | Baseline | Current | Delta |
|---|---:|---:|---:|
| scheduler128 | 710.74 | 78.71 | -88.9% |
| events64 | 166.48 | 77.47 | -53.5% |
| lookup256 | 101.51 | 6.68 | -93.4% |
| lookup4096 | 1230.44 | 7.15 | -99.4% |

Feedback loop: `python3 engine/test/scheduler_feedback.py` builds the engine, runs `test_scheduler_invariants.c`, profiles `bench_scheduler.c`, and compares against `engine/test/scheduler_baseline.json`. Invariant suite: 30/30 pass; existing `test_scheduling`: 45/45; ASAN pass; TSAN clean.

## Done

### 1. Task registry and mute path

- Replaced the linear `find_task` scan with an open-addressed pointer hash registry (stores array indices), preserving safe rejection of NULL, bogus and stale handles.
- Added propagated `_Atomic bool effectively_muted`; `task_is_muted` is one atomic load with a thread-local fast path for the current task, no parent walk.
- Hot paths use `current_task` directly: reschedule, completion and cancel no longer look up the task.
- Cancel walks the child array directly and emits one audio cancel per newly cancelled task; no full task-array rescan.
- Completion/cancelled checks are lock-free atomic loads.

### 2. Reschedule syscalls and locking

- Merged the double lock per reschedule into one critical section.
- Scheduler thread now owns `timerfd` exclusively; producers never call `timerfd_settime`.
- Producers signal `eventfd` only when `scheduler_sleeping` is set under the mutex; wake is coalesced and cleared before firing callbacks.
- Scheduler loop drains due events before sleeping, including events pushed during callbacks; no wake syscalls while firing.

### 3. Audio event path

- Batched ring drain in `process_audio_events_pre`: one atomic pointer/`num_msgs` update per block instead of per message.
- Coalesced contiguous same-sink `NODE_SET_SCALAR` runs: pre writes disjoint frame segments; post processes only the last event.
- Replaced the fixed 256-entry cancellation array with a growable hash table; fixes silent drops after 256 distinct cancelled tasks.
- Fixed post-processing to run forward so later events overwrite earlier head writes.
- Added tests for >256 cancellations, multi-write post state, and offset alignment.

### 4. Small fixes

- `defer_quant_offset` now honors `offset`, shares implementation with `defer_quant`, and guards zero quantization.
- Left lookahead horizon (`BUF_SIZE * 32`) and batch size unchanged.

## Further optimization

- **Task reclamation / ABA safety:** task structs are still retained so handles stay valid; `find_task` after completion is still required by tests. Introduce opaque generation-tagged handles (index + generation) before freeing retired tasks. Same applies to the hash table retaining slots.
- **Cancellation table lifetime:** table now grows correctly but never prunes entries. Add task-generation keys and prune entries for retired tasks, or bound by active tasks.
- **Audio heap compaction:** `AudioPending` copies the full `audio_instruction` during heap swaps and into `active_events`. Store heap slot indices or compact per-type records; reuse storage slots.
- **Ring producer atomics:** `push_msg` still does two atomics/RMWs per message and the queue is documented SPSC. Revisit producer batching or a one-atomic SPSC protocol; keep multi-producer assumptions explicit.
- **Timer housekeeping:** timerfd is not explicitly disarmed when the heap becomes empty; harmless spurious wake possible if a stale timer remains.
- **Lookahead and batches:** tune `BUF_SIZE * SCHEDULER_LOOKAHEAD_SUBBLOCKS` (latency vs jitter margin) after the above; consider sizing `pending_batch` per wake. Tests derive dispatch ticks from the constant now, so tuning is safe.
- **Profiling quality:** lookup runs are ~1–2 ms total; increase `LOOKUPS` in `bench_scheduler.c`, or raise `--repeats` in the script, for sub-ns confidence. Add ASAN/TSAN modes to the script, plus a real delayed-timer test and concurrent push/cancel stress test.

## Other runtime optimizations

### Engine / audio callback

- **Node reclamation:** `trig_end` only excludes a node from the render plan and unlinks finished mix-bus sources; `NODE_REMOVE` sets the same flag. Nodes are never unlinked from `ctx.graph` or freed, so every synth/voice leaks and all dead nodes are still walked on each plan rebuild.
- **Render plan cost:** `render_plan_contains` is a linear scan per node (O(n²) per rebuild), `render_plan_build` recurses over all inputs each rebuild, and `render_plan_reserve` may `realloc` on the audio thread. Add a per-node visit generation stamp and preallocate/build outside the callback. `kill_on_end` sets `trig_end` during render without bumping `graph.generation`, so stale plan ops keep dereferencing dead nodes.
- **Write path:** `write_callback` calls the `write_sample` function pointer and multiplies `main_vol` per sample/channel. Dispatch once per stream on format, fold `main_vol` into the specialized conversion loop, and consider vectorized interleave/convert.
- **Scope publish:** `ctx_main_scope_publish` copies `2 * frames` doubles plus atomics into the scope ring every block unconditionally. Gate it on an atomic subscriber flag.
- **Mix bus / DAC mixing:** `mix_bus_perform` walks the source linked list and checks `trig_end` per frame; convert to `block_perform` over a dense source array and prune once per block. `write_to_dac` branches on `output_num` per frame; specialize add/overwrite.
- **Per-note overhead:** `play_node_dur` mallocs/frees `ClosePayload` per note; pool or embed it. `record_push` takes the recorder mutex before checking `recorder.node != source`; check lock-free first and `memcpy` full blocks at volume 1. `read_inputs` reloads capture pointers per block and branches per frame.

### Synth graph GC

- Old `engine/node_gc.c` (deleted in `ae29eecf`) walked `ctx->graph` every 100 ms on a detached thread and unlinked/freed `trig_end` nodes, freeing `state_ptr` separately. Not safe now: raw `Node *` live in the cached render plan, audio message ring, `event_heap`, `active_events` (pre→post), scheduled `ClosePayload` (`play_node_dur`), mix lists, `recorder.node`/`recording_node`, and YLC `NodeRef` values held in closures/globals. Control/scheduler threads also mutate connections/graph while the audio thread mutates graph/mix lists, and old GC did not bump `graph.generation`.
- Node layout changed: `state_ptr` and `output.buf` are usually inline in the node allocation, and `buf_ref`/`array_to_buf`/`hw_inlet` alias `output.buf`. Freeing is `free(node)` only; never free state or output separately.
- Viable design: audio thread sweeps during `render_plan_build` (it already walks `ctx.graph.head`), unlinks `trig_end` nodes from graph and mix lists, bumps generation, and pushes them onto a lock-free retire queue. A background thread only frees retired nodes after a grace period.
- Before freeing, clear/reject queued events and `ClosePayload` references, clear recorder pointers, and either guarantee `NodeRef`s are not reused after `trig_end` or switch handles to generation-tagged indices (like scheduler tasks). Unlinking without freeing still fixes graph-walk growth and plan rebuild cost.

### Generated synth / DSP

- Hoist input/output buffer pointers and bounds checks out of the per-frame adapter loop; emit one-time pointer loads per block with `noalias`/`restrict` so LLVM can hoist and vectorize (`node_read_lane` currently checks null/bounds every input per sample).
- Implement the stubbed bundle passes: constant-fold ctor-captured constants into kernel/frame and inline nested synth kernels at MIR level.
- Cache control-rate math in kernels. OTT recomputes `pow`/`exp` thresholds every sample per band; `ks_ladder` calls `exp` per sample; `fir8` recomputes `sin`/`cos` taps on phase change; `freq_shift` calls `cos`/`sin`/`fmod` per sample. Use `biquad_tick`'s change-detection pattern.
- Replace shared libc `rand()` in DSP random kernels with per-voice xorshift/PCG state.

### Language runtime

- Plain `dup`/`drop` lower to out-of-line `__ylc_dup`/`__ylc_drop` calls; only `drop-reuse` is inline. Emit the rc fast path in IR and keep the call for the slow path.
- Strings, arrays, closures and list nodes allocate via `malloc`; size-class freelists or a range-delete arena would cut hot-loop cost.
- `mir_coro_fuse.c` only diagnoses edges; coroutine frames and reset records still `malloc` per constructor. Implement the coroutine fusion pass (`docs/coroutine_fusion_plan.md`, `docs/deforestation-design.md`).

## Risk

- Retired task memory still grows with the number of patterns started; cancellation hash entries also persist for process lifetime.
- Refactors of static internals require test updates because the suite includes implementation files directly.
- Invalid-handle guarantees depend on the hash registry; do not remove validation without generation-tagged handles.
