# The audio engine worker pool

The DSP worker pool splits per-block rendering work from the audio callback
thread across background worker threads. This document covers the whole path:
how nodes become dispatchable jobs, the dispatch modes, the Linux futex
pool design, the platform fallback, configuration, profiling, and the tests.

## Where the code lives

| File | Role |
|------|------|
| `libs/engine/engine_core.c` | Builds and executes the render plan; calls into the pool |
| `libs/engine/render_split.c` | Groups plan ops into worker regions, batches and dependency edges |
| `libs/engine/render_workers.c` | The worker threads, dispatch and barrier (this document's focus) |
| `libs/engine/audio_affinity.c` | `YLC_AUDIO_CPUS` process-wide CPU mask |
| `libs/engine/audio_profile.c` | Callback and pool timing metrics (`YLC_AUDIO_PROFILE=1`) |
| `test/bench_dsp/` | Offline and live benchmark harness |
| `libs/engine/test/test_render_workers.c` | Pool correctness tests |
| `libs/engine/test/test_audio_affinity.c` | CPU mask parser tests |

## Thread safety in `@Audio`

Every function called by `@Audio` must be thread-safe. This includes nested
synths, external functions and callbacks such as the processor passed to
`feedback_net`. Different instances can execute the same code concurrently.

* Only mutate state and output owned by the current synth instance. Keep
  delay lines, counters and random generators private to each instance.
* Share samples and lookup tables only while they are read-only. Keep
  their storage alive and unchanged until every reader has finished.
* Use a graph input for a live signal so the planner can order its producer
  before its consumers.

`buf_ref` copies the descriptor and `array_of_buf` exposes the samples.
In [the runnable alias example](../examples/buffer_alias.ylc), writing
`a[0]` changes `b[0]` from 0.25 to 0.75. The example runs sequentially.
A concurrent read through `b` during that write would be a data race.

## From nodes to jobs

Every audio callback renders the current graph via `render_plan_execute` in
`engine_core.c`. The plan is a flat list of ops in producer-first order.
The JIT runtime marks new `@Audio` instances worker-safe by contract.
It does not check function purity. The engine also marks its internal
mix bus safe.

### Graph analysis

`render_plan_build` starts at each output and follows inputs and mix
sources upstream. It emits each producer once, before its consumers.
Arrows below show audio flow. Numbers in parentheses are dependency stages.

```text
                  +--> LPF (1) --+
Oscillator (0) ---+              +--> Mix (2) --> Output (3)
                  +--> HPF (1) --+

One valid plan
  index     0        1      2      3      4
  op       Osc      LPF    HPF    Mix    Output
  inputs    -        0      0     1,2     3
```

Within a region, a producer with no dependencies starts at stage zero.
Each consumer follows its latest producer by one stage. A direct bus
write forces a serial boundary. The internal summing mixer above reads
its inputs and writes its own buffer, so it can participate in a region.

```text
[worker region A] --> [direct bus write] --> [worker region B]
      parallel              serial                parallel
```

The callback reuses the plan until the graph generation or recorder
source changes.

### Choosing jobs

`render_split_build` in `render_split.c` walks that list and annotates each op:

* A *region* is a maximal run of worker-safe, non-bus ops.
* Inside a region, ops of the same dependency stage group into a *batch*
  (`worker_span`); cross-stage dependencies inside a region become *worker
  edges* (`worker_deps`/`worker_edge`).
* A region without internal edges forms one flat batch even when outside
  dependencies gave its ops different stages.
* Independent chains get one job per root. Each lane follows the producer's
  single outgoing edge until the chain ends. If all branches converge on
  one mixer, the callback runs that mixer and its linear tail once.
* Nine or more independent, equal-width groups can use the chain dispatcher.
  Each group starts at one root and occupies consecutive plan slots.
  Only edges to the shared mixer may leave a group. The mixer can feed
  a linear tail. Nine groups cover the default eight helpers and callback.
  Profiling includes these jobs under `chains`.
* Other forks and joins use the ready queue. The planner caps lanes at the number of roots plus the
  extra outgoing edges at each fork.

```text
Worker-safe op without a direct bus write?
  no  --> Serial
  yes --> Inspect the region
            |
            +-- Independent ops -------------> Flat batch
            +-- Flat inputs, one join -------> Flat batch, then serial tail
            +-- Independent chains ----------> One job per chain
            |   optionally joining one mixer
            +-- Independent voice groups ----> One job per voice
            +-- Other forks and joins -------> Ready queue
```

### Example schedules

Time runs left to right. These illustrate possible assignments after
parallel dispatch. Bar lengths are schematic.

**Flat batch.** The 96 pads in [drones_profile.ylc](../examples/drones_profile.ylc)
supply 96 jobs. Each pad runs its eight oscillator lanes internally.

```text
Pad 1  --+
Pad 2  --+--> Stereo mix --> Output effect --> DAC
 ...     |
Pad 96 --+

Callback  [Pad 1][Pad 4] ... [wait] | [Mix][Output]
Helper 1  [Pad 2    ]    ... [    ] |
Helper 2  [Pad 3][Pad 5] ... [    ] |
                                    ^ all pads complete
```

**Independent chains.** Each thread follows its oscillator directly into
its filter. The filters can start at different times.

```text
Osc A --> LPF A --+
Osc B --> LPF B --+--> Mix --> Output
Osc C --> LPF C --+

Callback  [Osc A][LPF A][wait] | [Mix][Output]
Helper 1  [Osc B      ][LPF B] |
Helper 2  [Osc C   ][LPF C]    |
                               ^ all chains complete
```

**Grouped voices.** The 32 voices in [fork_join.c](../test/bench_dsp/fork_join.c)
each run four ops as one job. The callback runs the shared tail once.

```text
Job  1  [Osc -> Filter A, Filter B -> Local mix] --+
Job  2  [Osc -> Filter A, Filter B -> Local mix] --+--> Mix -> Output
 ...                                               |
Job 32  [Osc -> Filter A, Filter B -> Local mix] --+
```

**Fork and join.** In the graph above, only the oscillator starts ready.
Each filter completion decrements the mixer's pending count. The thread
that claims the newly ready mixer may be a helper.

```text
Callback  [Osc][LPF        ][Mix][Output]
Helper 1       [HPF    ]
Mix pending  2         1    0
```

### Live plan capacity

`init_ctx` reserves and touches storage for 4,096 render ops, 8,192
index slots, 4,096 dependency traversal entries and 266,240 edges
(about 6.5 MiB on Linux x86-64). Each op can take 64 inputs and belong
to one mix list. The limit includes mixers, filters and private recorder
ops. A voice can use several ops. Offline plans grow on demand.

The planner walks dependencies iteratively. It indexes completed ops
and tracks active ancestors separately to reject cycles. A cycle or
capacity overflow silences the entire block, increments `rejected_plans`
when profiling and retries next block. Remove the offending connection
or excess nodes to resume. Ended voices keep their final samples and
invalidate the cached plan once after mixing.

Live plan storage never grows in the callback. Debug tracing still writes
to stderr on rebuild. Set `YLC_TRACE_RENDER_PLAN=1` before startup only
for diagnosis.

### When to dispatch

Single ops stay serial. Above 1,024 op-frames, eligible regions dispatch
immediately. Smaller regions time three serial blocks. If the fastest
takes at least 20 µs, they try three parallel blocks. Workers stay enabled
if the fastest parallel block takes under 90% of the fastest serial time.
The trials use actual blocks and never replay DSP. Rebuilding the plan
or changing the small block size restarts calibration.

Check `skipped` for batches kept serial and `flat`, `chains` and `graph`
for actual dispatches. All paths mix in plan order.

## The Linux futex pool

`render_workers.c` implements the pool as a futex-based job counter under
`#ifdef __linux__`. Dispatch publishes a batch in plain atomics and wakes
helpers with `FUTEX_WAKE`, so no helper ever queues on a mutex and a wake
storm of N threads does not serialize through one lock.

### Claiming jobs and waiting for completion

The callback reserves job zero. Each free thread claims the next index
from the same atomic counter. A faster thread can take more jobs.

```text
Callback publishes jobs --> generation++ --> FUTEX_WAKE
                                   |
                     shared claim counter (1, 2, 3, ...)
                                   |
Callback  [0][4][7][10]      [wait] | continue
Helper 1  [1][5][8][11][13]         |
Helper 2  [2-------][9------------] |
Helper 3  [3][6-------][12-----]    |
                                    ^ remaining == 0
```

Each completed job decrements `remaining`. Once the callback runs out
of unclaimed jobs, it waits only for work already claimed.

```text
               +-------------------------------+
               v                               |
         remaining == 0? -- yes --> Continue   |
               |                               |
              no                               |
               v                               |
         Spin budget left? -- yes --> pause ---+
               |                               |
              no                               |
               v                               |
         FUTEX_WAIT(remaining, observed) -------+
```

The last helper to finish wakes the callback if it parked. The callback
rechecks the counter before reusing any buffers.

### State

```c
static atomic_uint generation;   // batch id, helpers park on this word
static atomic_ullong claim;       // packed batch state (below)
static atomic_uint remaining;     // jobs not yet performed
static atomic_bool active;        // one dispatcher at a time
static void (*job_perform)(void *, int);
static void *job_data;
```

The claim word packs the whole batch into one 64-bit atomic:

```
[ generation: 32 ][ job count: 16 ][ next index: 16 ]
```

Index 0 is reserved for the dispatcher itself; worker claims start at 1 and
the batch is drained once the index reaches the job count. A single word
matters: a helper woken from a stale generation cannot swallow an index of the
*next* batch during its publish window. With separate `next_job`/`job_count`
atomics this race is real — a late helper could claim between the two stores,
consume an index, and the barrier would wait forever.

### Protocol

```
dispatcher                              helper
----------                              ------
lock dispatch_lock                      park: futex_wait(generation, seen)
  remaining = jobs
  job_perform, job_data
  active = true
  publish claim word      (release)
  generation++            (release)
unlock dispatch_lock
futex_wake(generation, jobs-1)          wake -> acquire load generation
run_jobs(0)                             try_claim -> run -> remaining--
                                        last helper to finish batch wakes dispatcher
spin, then futex_wait(remaining)
active = false
```

Properties:

* **Claim validity**. The full generation must match. A successful CAS
  reserves one index and acquires the current payload, even when the packed
  value repeats after wrap. The final increment fits because the index is
  strictly below the 16-bit job count.
* **Lost wakes**: helpers park with `futex_wait(generation, seen)`. The kernel
  re-checks the value under its bucket lock, so a wake racing with a park
  either arrives before the sleep (the worker sees the new generation on its
  next loop) or wakes the sleeper. No wake is lost.
* **Progress**. The dispatcher drains unclaimed work after job zero.
  Each job must finish independently. A preempted helper holding a claim
  can still delay the entire callback.
* **Single dispatcher**: `active` plus `dispatch_lock` make a concurrent
  second dispatch return `false`, so the caller falls back to serial work.
  Batches smaller than two jobs, or larger than `CLAIM_MAX_JOBS` (65535),
  are also rejected for serial rendering.
* **Shutdown**: `stop_workers` drains any in-flight batch, then bumps the
  generation and wakes all parked helpers; workers check `stopping` after
  every generation change.

The dispatcher spins for up to `BARRIER_SPINS` iterations before sleeping.
Duration depends on the processor. Only a helper finishing the last job
issues a barrier wake.

### Why not the old condvar pool

The previous design woke all helpers with `pthread_cond_broadcast`, which
serializes N woken threads through one mutex, and parked every helper twice
per batch (pool condvar, then barrier condvar). On the synthetic pool
benchmark (64 small jobs per dispatch) that cost 44 µs median at 8 workers;
the futex pool does the same dispatch in 22 µs, and collapses the 16-worker
tail from p99 668 µs to 61 µs.

## The ready-graph mode

Roots are distributed round-robin across lanes. Each lane pops its
own atomic stack first, then steals from other lanes. Each op enters
a stack at most once per dispatch. The barrier protects reuse.

The last producer runs one newly ready consumer locally and pushes
surplus consumers onto its stack.

```text
Lane A  Osc -> Filter B ---------+
          |                      +-> Mix -> Output
Lane B    +--> Filter A ---------+
               stolen         last finisher continues
```

With at least one root per lane, idle lanes return after a failed steal.
The remaining producers drain later work. A late fork may therefore run
with fewer lanes. With fewer roots, idle lanes register and rescan before
sleeping on `graph_ready`. The mutex protects sleep and completion
accounting. Flat batches, chains and independent groups bypass this path.

## Non-Linux fallback

Outside Linux the file compiles the previous condvar implementation: one
mutex, a `ready`/`done` condvar pair, a `pending`-lane barrier. Same API, same
semantics, worse scaling. `YLC_AUDIO_CPUS` is ignored with a warning.

## Configuration

* `YLC_AUDIO_WORKERS` — number of worker threads, 0..32, default **up to 8**.
  Linux caps the default at the allowed CPU count and disables workers
  below two CPUs. Explicit counts override this cap.
  `0` disables dispatch entirely (serial rendering).
* `YLC_AUDIO_CPUS` — sets the initializing thread’s CPU list, e.g.
  `0-13` or `0,2,5-9`. The mask is applied to the initializing thread before
  any engine thread exists; workers, the audio backend callback and the
  scheduler thread inherit it. Threads keep freedom to migrate inside the
  mask, so bursts of external load stall audio far less than per-thread
  pinning would. Per-thread pinning (`YLC_AUDIO_CPU_MAP`) was measured worse
  on this workload and has been removed.

  When unset, Linux keeps CPUs rated at least 80% of the highest allowed
  maximum frequency if all frequencies are available and at least two CPUs
  qualify. `all` preserves the inherited mask. Affinity also applies with
  workers disabled. Existing threads retain their own masks.

  On hybrid laptops (P-cores plus low-power cores) the mask is the single
  biggest tail-latency lever: excluding the 2.5 GHz E-cores cut the 64-drone
  callback budget p99 from ~95% to ~77% of the 6 ms budget.

Invocation for headroom-critical runs:

```
YLC_AUDIO_WORKERS=8 YLC_AUDIO_CPUS=0-13 ./build/ylc patch.ylc
```

## Profiling

Build with `make engine AUDIO_PROFILE=1` after the normal build. Set
`YLC_AUDIO_PROFILE=1` at runtime to capture up to 65,536 callbacks.
Run `make engine` to compile out profiling again. Reporting at
exit or via `audio_profile_report ()` stops collection. Each helper writes
its own counters. The dispatcher collects them after the barrier.

| Metric | Interpretation |
|---|---|
| `callback_us`, `budget_pct`, `over_budget` | Wall time, percentage of available time and deadline misses |
| `render_us`, `rebuild_us`, `mix_us` | Total render time, planning and ordered output mixing |
| `callback_dsp_us`, `helper_dsp_us` | DSP time on the dispatcher and summed across helpers |
| `callback_jobs`, `helperN_jobs` | DSP ops executed by each thread, including serial work on the callback |
| `helper_dsp_pct` | Summed helper DSP time divided by dispatch wall time times pool size |
| `first_helper_us` | Longest delay per callback from dispatch publication setup to first helper DSP start, zero if none |
| `completion_gap_us` | Longest gap per callback from final DSP completion on any lane to the callback observing the barrier clear. Zero without timed parallel work |
| `worker_wait_us`, `spin_us`, `sleep_us`, `sleeps` | Barrier wall time, Linux spin time, futex wait time and wait attempts |
| `graph_us`, `chain_us` | Total dispatch time for each region type |
| `ready_wait_us`, `helper_ready_us` | Dispatcher and summed helper condition waits, including lock reacquisition |
| `graph_lock_us`, `helper_lock_us` | Dispatcher and summed helper mutex acquisition times |
| `underrun_notices`, `underrun_writes` | Backend underrun counters |

`worker_wait_us` includes time spent waiting for unfinished jobs.
`completion_gap_us` starts after the last DSP op, including when the
callback finishes last. It includes queue bookkeeping, synchronization
and scheduling delays. It cannot isolate OS wake latency. Compare
individual callbacks before attributing outliers. Percentiles for two
metrics may come from different callbacks.

These wall times overlap. Summed helper times can exceed the callback
duration and include preemption. Repeat timing runs without profiling to
exclude instrumentation cost.

### Offline comparison

Build with `make all runtime-lto`. Each command compiles once and checks
matching output hashes across the requested helper counts.

```sh
WORKERS="0 2 8" VOICES=64 FRAMES=256 SHAPE=flat test/bench_dsp/run.sh
YLC_AUDIO_PROFILE=1 WORKERS="0 8" VOICES=64 FRAMES=32 SHAPE=branches test/bench_dsp/run.sh
REBUILD=1 YLC_AUDIO_PROFILE=1 WORKERS="0 8" VOICES=128 SHAPE=fanin test/bench_dsp/run.sh
```

Choose 1–128 voices and 1–`BUF_SIZE` frames. `flat` mixes independent
voices. `branches` adds a filter per voice. `tail` sums voices before a
shared filter. `fanin` sums independently filtered branches. `REBUILD=1`
invalidates the plan every block. `REBUILD=churn` alternately removes and
restores one branch before timing each callback (at least two voices).
`LIVE=<seconds>` uses silent PulseAudio
playback and reports subblock timings without an output hash.

## Measured effect

Historical offline results for 64 voices and 2048 blocks, originally
reported as 512 frames. The current Linux harness uses 256 frames.

| config | median | p99.9 | max | CPU |
|--------|--------|-------|-----|-----|
| serial | 278 µs | 514 µs | 573 µs | 0.63 s |
| 8 workers, condvar pool | 143 µs | 812 µs | 914 µs | 1.30 s |
| 8 workers, futex pool | 112 µs | 197 µs | 268 µs | 1.24 s |

64-drone pad, live audio, 8 workers, 30 s trials: budget p99 ~95% → ~77% with
`YLC_AUDIO_CPUS=0-13`, over-budget callbacks from 2-4 to 0-1, zero underruns.

## Tests

* `libs/engine/test/test_render_workers.c` — rejects dispatch before init and
  for sub-2 job batches. Checks every index across 4000 varying batches
  and concurrent dispatcher rejection. Linux also checks maximum and oversized batches
  and both generation boundaries.
* `libs/engine/test/test_audio_affinity.c` — single id, list and range forms
  of `YLC_AUDIO_CPUS`; malformed values (empty, `abc`, `5-`, `1,,2`, `-3`,
  `3-1`, `1-2-3`, trailing comma, out-of-range ids) must leave the process mask
  untouched; unset selects the default mask and `all` preserves it.
* `make -C libs/engine test` runs both plus the rest of the engine suite.

## Known limits

* Narrow graphs still take a mutex to park and wake idle lanes.
* Batches above 65535 jobs fall back to serial rendering.
* The process mask only covers threads created after engine init; engine
  init order (`render_workers_init` → `start_audio` →
  `scheduler_event_loop`) guarantees all engine threads inherit it.
* Workers are plain CFS threads; external desktop preemption still causes
  occasional over-budget callbacks. Scheduling policy alone cannot guarantee deadlines.

## Multicore implementation review

The review covers playback. Shutdown was excluded. Paths below are relative
to `libs/engine` unless stated otherwise. The original review reproduced the
generation hang. Follow-up tests cover live edits and replacement aliases.

### First fixes

* **P0, fixed — Linux hang at dispatch 65,536.** `try_claim` compared a
  truncated 16-bit ID with the full generation. Every lane rejected job
  one onward, leaving the dispatcher waiting forever. At 48 kHz and 256
  frames this took about 350, 175, 87 or 44 seconds for 1, 2, 4 or 8
  dispatches per block. The original suite passed. A longer test timed out
  at the boundary. A temporary masked comparison survived 131,073 batches.
  The implemented fix retains all 32 generation bits and uses 16 bits each
  for count and index. Exact CAS alone cannot prevent repeated values.
* **P1, fixed — early publication.** A helper could observe the new
  generation, reject the old claim and park again after the wake. Publish
  payload and claim before the generation release store. Acquire the
  previous dispatcher's completion when taking ownership.
* **P2, partially fixed — barrier overhead.** The dispatcher no longer
  wakes itself or retries exhausted claims on every spin. A last helper
  still wakes a spinning dispatcher. Measure syscall frequency before
  introducing a waiter flag and test the sleep transition for lost wakes.
* Regression coverage now crosses both counter boundaries under an alarm,
  checks maximum and oversized Linux batches and checks each index individually.
  An aggregate sum could hide one missing job and one duplicate.

### Correctness priorities

1. **P0 — live edits, addressed for submitted graphs.** The producer marks
   nodes and their inputs before submitting playback, wiring or recording.
   Private construction stays synchronous. After submission, immediate
   rewiring, piping and replacement use the scheduler queue and inherit
   its timing, cancellation, mute and capacity rules. The audio thread
   applies changes before planning. The producer prepares one mix bus per
   target slot. Installation and source insertion happen together. Duplicate
   insertions are ignored and reconnecting a bus starts a fresh list.
   Keep the single-producer contract. Low-level `node_connect_input` is for
   private construction or the audio thread. Native consumers must rebuild
   against the changed `Node` and `audio_instruction` layouts.
2. **P1 — aliases, partially addressed.** Replacement preserves destination
   routing and serializes both handles because they share state and output.
   `buf_ref` still copies a signal descriptor. Node identity in
   `render_split.c` cannot reveal all shared storage. Allow immutable
   sample sharing, track live producers and check overlapping writable
   buffers in debug builds. Serialize unresolved mutable aliases.
3. **Eligibility by contract.** The compiler no longer uses a function
   name allowlist or forces callbacks to run serially. Authors must follow
   the thread safety rules above. `test/test_worker_eligibility.sh` checks
   direct, shadowed, nested and indirect calls, `feedback_net`, standard
   math and oscillators with and without the module cache.

### Scheduling and synchronization

* **P1 — preemption.** A claimed job cannot be reclaimed safely. Measure
  wake delays separately from DSP time, align helper scheduling with the
  callback, start expensive jobs early and reduce parallelism under CPU
  pressure. Returning on timeout would let workers write reused buffers.
* **P1 — ready queue.** Atomic pending counts and local handoff are
  implemented. Per-lane stacks now support stealing. Profile late forks separately.
* **P2 — contention.** Measure CAS retries and cache-line traffic. Separate
  hot counters from read-mostly metadata if warranted. Compare small
  contiguous claims for uniform voices with individual claims for uneven
  jobs.
* **P2 — spin and dispatch.** Calibrate actual spin time, sleep frequency
  and tail latency across CPUs. Evaluate ARM yield and shorter budgets.
  Consider trylock with serial fallback or atomic dispatcher reservation
  if `dispatch_lock` contention is measurable.
* **P2 — lane count, addressed.** Independent chains and bounded graph
  lanes reduce idle participation.
* **P2 — critical path.** FIFO can defer a long chain behind independent
  leaves. Prioritize downstream depth, then evaluate measured kernel costs.
* **P2 — edges, addressed.** Repeated inputs share one edge. Regions
  with no internal edges now use flat batches.

### Planning and mixing

* **P1 — rebuild cost, addressed.** Traversal and splitting share a
  reusable node index. Linear lookup remains available on allocation failure.
* **P1 — callback work.** Live storage is fixed and trace settings are
  cached. Move optional trace formatting and stderr I/O off the callback.
* **P1 — incomplete plans and cycles, addressed.** Failed builds never
  run a partial plan. Duplicate insertion into the same mix bus is ignored.
* **P2 — ended voices, addressed.** Rebuilds prune ended roots and mix
  sources after their final block.
* **P2 — dispatch threshold.** Validate the small-batch trials across more
  kernels and CPU configurations, especially under frequent graph changes.
* **P2 — deterministic mixing.** Mono-to-stereo and matching layouts now
  use contiguous addition loops. Shared buses walk the source list once
  per block and add each source in list order, preserving per-sample
  summation order.

### Affinity and profiling

* Include the participating callback in CPU budgeting. Benchmark physical
  cores before SMT siblings. Compare topology and measured DSP throughput
  with the frequency heuristic. Query CPU availability outside Linux.
* Explicit lists can widen inherited masks. Consider intersecting with the
  original allowed set. Keep affinity constant during serial comparisons.
* Helper timing, dispatch counts, wake delay, queue contention, spin,
  sleep, mixing, rebuilds and the gap from last DSP completion to barrier
  exit are instrumented.

### Baseline and verification backlog

One pre-fix offline run of `test/bench_dsp/run.sh` used 64 voices, 2048
blocks and 256 frames on Linux. All configurations produced hash
`47bac0cb7b3b9166` and zero budget misses.

| Helpers | Median µs | p99.9 µs | Max µs | CPU ms | Speedup |
|---:|---:|---:|---:|---:|---:|
| 0 | 278 | 494 | 579 | 609 | 1.00× |
| 2 | 165 | 292 | 346 | 915 | 1.69× |
| 8 | 99 | 168 | 171 | 1077 | 2.80× |

Eight helpers cut median latency by 64% at 77% more CPU time. Only about
two observations populate the upper 0.1%. Live harness timings cover engine
subblocks and exclude partial blocks from percentiles. The harness ignores
`WS`. These flat results cannot establish ready-graph performance.

* Benchmark 2–128 voices, uneven costs, independent chains, wide fan-in
  and fan-out, long serial chains, voice churn, mixed eligibility, 16–512
  frame blocks, competing CPU load and runs longer than ten minutes.
* `test/test_recorder.c` holds a worker batch open during rewiring and
  replacement. It checks the next block, alias serialization, duplicate
  insertion, disconnect, bus reuse, termination, allocation failure, cycles,
  capacity recovery and a 4,096-node chain on a 128 KiB thread stack.
* Add forced publication interleavings, randomized DAG comparisons against
  serial output, disabled workers, single-CPU masks and maximum
  worker counts. Run ThreadSanitizer on engine and generated
  kernel state ownership. Verify live playback and non-Linux behavior.
* Keep the futex pool. Prioritize live ownership and eligibility, then
  instrumentation, dispatch sizing, indexed allocation-free planning,
  measured queue improvements and deterministic mixing.

### Fixed-plan benchmark

Linux offline, 48 kHz, 32 frames, 128 filtered branches, profiling on,
2,048 blocks per run. Each block has 667 µs. Serial and parallel output
hashes matched for each workload. No plans were rejected.

| Rebuild mode | Helpers | Plan p99.9 µs | Callback median µs | Callback p99.9 µs | Misses |
|---|---:|---:|---:|---:|---:|
| Forced | 0 | 56 | 160 | 342 | 0 |
| Forced | 8 | 45 | 74 | 172 | 2 |
| Churn | 0 | 64 | 147 | 1,089 | 3 |
| Churn | 8 | 126 | 74 | 1,002 | 4 |

Only two blocks lie above p99.9. Compare misses and maximum latency over
longer live runs before tuning the futex pool.


### Voice grouping benchmark

Eight helpers, 48 kHz, 256 frames, 4,096 blocks. Medians of three
alternating runs per build on the 130-op fork/join graph.

| Scheduler | Median µs | p99.9 µs | Process CPU s |
|---|---:|---:|---:|
| Ready queue | 196 | 761 | 5.21 |
| Grouped voices | 113 | 221 | 2.99 |

All six offline runs produced identical samples and met every deadline.
Set `CROSS_VOICE=1` to feed each local mixer after the first from its
preceding voice as well. This forces the general scheduler.


### Cross-voice handoff benchmark

Same settings with `CROSS_VOICE=1`. Median callback time fell from 179 to
168 µs and process CPU from 4.82 to 4.30 s. All outputs matched and no
deadlines were missed. The p99.9 ranges overlapped substantially across
three runs per build (432–1,458 µs before, 508–1,525 µs after).

### Work stealing benchmark

Eight helpers, cross-voice graph, 32,768 blocks per build. Against direct
handoff with a shared queue, median latency fell from 177 to 130 µs and
process CPU from 35.92 to 27.73 s. Output matched byte for byte with no
deadline misses. p99.9 fell from 915 to 368 µs in this run, but shorter
runs disagreed. Maximum latency rose from 2.86 to 3.03 ms.
