# Leaf module cache acceptance

The optional fresh-script leaf milestone passes its Math acceptance checks.
General task 5/6 remains incomplete: nested, plugin and live-session artifacts
are unsupported.

## Audit

Reviewed loader eligibility, canonical capture, graph ownership, initializer
placement, native partition/link failure, storage publication and key inputs.
No additional defect was found within the tested leaf boundary; no compiler
changes were made during this acceptance pass.

- Owner compilation and caller specialization use separate decoded graphs.
  The immutable interface is captured before caller inference.
- Required native roots resolve before publication or execution. Failed native
  loads discard the unpublished JIT and entry, then retry source execution.
- Source snapshot, module path, loaded-image identities, RC and native settings
  enter the key. Private manifests pair MIR/object checksums. Missing or invalid
  members rebuild; concurrent publication may miss but cannot accept a mixed pair.
- Scope remains conservative: one leaf, core builtin semantics, fresh standalone
  execution. Broader AST semantics still need auditing before expanding eligibility.

`python3 test/test_module_cache.py` passed during this pass. It covers cross-caller
Int/Double hits, arrays, callbacks, globals, aliases/effect order, aggregate last
values, source/optimization invalidation, damaged/swapped artifacts, valid-checksum
invalid native data, failed linking without effects, concurrent writers, unavailable
storage and nested/REPL bypass. Earlier serial passes ran codec/unit/ABI, MIR
metadata, Math, nested-source and whole-script-cache regressions; those were not
all rerun here.

The known broad `test_mir_pipeline` teardown crash remains a validation limit.
It occurs at `LLVMOrcDisposeLLJIT` for the first `perceus_pipeline` fixture. Replacing
only `mir_core.c` with HEAD reproduced it; this does not establish that all of HEAD
fails. See [ABI validation limits](module_abi.md).

## Startup measurement

Run [the benchmark](../test/bench_module_cache.py):

```sh
python3 test/bench_module_cache.py --rounds 15 --cpu 0 --opt O3 --output /tmp/module-cache-o3.json
python3 test/bench_module_cache.py --rounds 15 --cpu 0 --opt O0 --output /tmp/module-cache-o0.json
```

Measured 2026-12-17 on Linux x86-64, Intel Core Ultra 7 255H, CPU 0 affinity,
LLVM 21.1.8, lowering profiling disabled. Perceus RC uses its enabled default.
Flags are `--base /home/adam/projects/yalce -O3` or `-O0`, without `--cache`.
Raw samples, hashes and outputs are in [the JSON record](module_cache_benchmark.json).

Each sample starts a new process and measures launch through exit, including
runtime work. One unmeasured run per caller/mode warms filesystem pages. Modes
rotate within each round. Empty-cache directories are removed outside the timer;
warm artifacts come from a fourth, import-only caller. All three measured callers
share one Math bundle. This is empty-artifact startup, not cold-filesystem startup.

Workloads: 512 integer clamps and accumulation; 512 Double sine samples followed
by clamping/normalization; 64 callbacks plus shuffle and accumulation. Expected
outputs match exactly in all modes: `checksum=49483`, `valid=True`, and
`calls=64 sum=2016`. Random shuffle order does not change the checked sum.

Times are median milliseconds, with minimum–maximum spread; 15 samples per cell.

| Pipeline / caller | Source | Empty cache | Warm cache |
|---|---:|---:|---:|
| O3 / integer | 60.90 (55.56–63.78) | 67.94 (64.75–72.07) | 48.95 (48.49–51.03) |
| O3 / Double | 63.97 (62.41–73.80) | 70.09 (67.08–84.27) | 51.51 (49.71–60.87) |
| O3 / callback | 68.05 (64.76–75.32) | 75.45 (72.70–94.64) | 58.29 (55.26–69.47) |
| O0 / integer | 38.01 (37.31–40.44) | 41.67 (40.71–54.76) | 32.31 (31.68–35.58) |
| O0 / Double | 40.48 (38.56–53.17) | 44.98 (43.53–57.84) | 35.13 (34.28–47.34) |
| O0 / callback | 39.72 (38.78–41.10) | 43.94 (43.00–46.02) | 34.57 (33.23–36.81) |

At O3, warm medians improve 14–20% over source; empty-cache medians cost 10–12%
more. O0 warm improves 13–15%; empty costs 10–11% more. These are local end-to-end
results, not isolated import-stage costs or long-running throughput measurements.

For **each** pipeline, 45 measured empty-cache launches total `parse=45 infer=45
mir=45 native=45`; 45 warm launches total zero for all four imported stages.
Source mode emits no module counters. These counts establish skipped imported
work, not elapsed time. Caller inference, specialization, MIR passes, optimization,
codegen, linking and runtime still run; source reads/hashing also remain.

The module path emits `generic` CPU, empty explicit features, PIC relocation,
default code model and default codegen level. Its pipelines are `default<O3>` and
`globaldce,default<O0>`. The source path optimizes with a generic target machine
using default relocation, then emits through ORC's default host JIT configuration.
These are different paths/settings; the full timing difference cannot be assigned
solely to skipped module work. Lost cross-module optimization remains unmeasured.

The O3 bundle occupies 49,462 bytes: MIR 44,902, object 4,344, manifest 216.
O0 occupies 49,830 bytes. Caller objects are rebuilt, not stored in these bundles.

## Unsupported workloads and remaining serial work

Source inspection only: `loadqwen.ylc` imports Json/Opt/Gnuplot and uses CUDA/NVRTC
`dlopen`; `std/Json.ylc` also loads a library. `synth_demo.ylc` opens nested synth
recipes; `libs/engine/bindings/Synth.ylc` loads `libyalce_synth.so`. These fail the leaf/
plugin guard. No Qwen weights, GPU kernels or audio devices were started. There
is no Qwen, audio or NVRTC speedup evidence from this module cache.

Continue serially:

1. Audit/preserve AST-backed Arrays/Lists semantics; implement foreign graph IDs,
   dependency hydration and owner/caller destination mapping. Add independent
   nested hits, diamonds, helper-owned demands and transitive invalidation tests.
2. Restore plugin/library registration separately from runtime initialization;
   fingerprint those dependencies and add replacement/incompatibility tests.
3. Implement live-JIT transactions and retained MIR/code lifetimes. Test later
   specializations, redefinitions and old closures/audio nodes.
4. Add build/CPU identity and process-kill publication acceptance; resolve the
   broad pipeline teardown failure separately. Orphan `.pending-*` cleanup after
   a killed writer is not implemented; partial directories are never read as keys.
5. Once eligible, benchmark Qwen and synth startup/first use with stage timings,
   runtime throughput and unchanged output. Report NVRTC separately and measure
   partitioning's lost cross-module optimization.
