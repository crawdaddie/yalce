# Qwen2.5-0.5B-Instruct performance

## Instruct modules

Run from the repository root with the local snapshot configured in
[loadqwen_instruct.ylc](loadqwen_instruct.ylc).

```sh
build/ylc -i examples/qwen/loadqwen_instruct.ylc
# chat_n 32 "Hello";
# reset_chat ();
make -C examples/qwen check memcheck
python3 examples/qwen/check_instruct.py
build/qwen-env/bin/python examples/qwen/benchmark.py --instruct
```

[Generation](QwenGeneration.ylc) tokenizes turns and sends the uncached
suffix through [KV storage](QwenCache.ylc) and [forward](QwenForward.ylc).
[Decoder](QwenDecoder.ylc) composes [attention](QwenAttention.ylc) and
[MLP](QwenMlp.ylc). [Output](QwenOutput.ylc) controls sampling.
[Plots](QwenPlots.ylc) are optional. Open that module where enabling plot calls.

## BF16 prefill and decode

[Linear](QwenLinear.ylc) uses [cuBLAS](QwenBlas.ylc) for multi-row
projections and a warp per output for decode. The local installation
requires `/opt/cuda/lib64/libcublas.so.13`. Activations and KV use BF16.
Projections accumulate in FP32. Logits stay FP32. KV across 24 layers
costs 12 KiB per token, or 384 MiB at 32,768 slots, half the previous size.

[FlashAttention](QwenFlashAttention.ylc) uses four warps per block.
They share 64-row K/V tiles across 64 queries and asynchronously load
the next tile into a second buffer. Head width must be 64. One-row
decode splits the history across 32 warps. Output and down projections
add directly into the residual. SwiGLU reads packed gate/up rows directly.

### Attention tile sweep

The new kernel distributes neighboring rows across shared-memory banks
and uses base-2 exponentials with scaled scores. It updates the running
softmax once per key tile. The 64×64 variant uses 32 KiB of shared memory
per block and keeps the existing 128-thread launch.

Each range covers two CUDA event runs with five timed launches per run,
using zero-filled BF16 inputs. The revised 64×16 control includes the
layout and softmax changes. Most of the gain already appears there.

| Query × key rows | 4,096 tokens (ms/layer) | 16,384 tokens (ms/layer) |
| --- | ---: | ---: |
| Original 64×16 | 3.739–3.834 | 53.730–53.913 |
| Revised 64×16 | 1.940–1.962 | 29.921–38.992 |
| 64×32 | 1.771–1.793 | 30.639–31.930 |
| 128×32 | 2.458–2.801 | 33.852–41.441 |
| **64×64** | 1.828–2.012 | 27.415–29.419 |
| 128×64 | 2.247–2.464 | 30.335–31.458 |

Selected 64×64 for long prompts. The full profiler measured 0.134,
1.775 and 27.411 ms at 1,024, 4,096 and 16,384 tokens respectively.

A fresh YLC comparison used the long-context prompts below, one warmup
and three timed requests per length. Median first-token latency fell from
0.293 to 0.232 s at 4,096 tokens and from 2.429 to 1.769 s at 16,384.
All 32 greedy IDs matched at 4,096. At 16,384 the first difference was
output 29 (6351 originally, 476 now). Decode code was unchanged.

### Previous CUDA event profile with 64×16 tiles

Run `make -C examples/qwen profile`. [The profiler](profile.cu) averages
five launches after one warmup on zero-filled buffers. These are isolated
GPU timings in ms per layer, excluding allocation and host dispatch.
The custom Tensor Core kernel uses FP32 activation I/O. cuBLAS uses BF16
I/O and includes residual addition for O and down. Both use BF16 products.
Each projection total sums QKV, O, gate/up and down.

| Input tokens | Custom projections | cuBLAS projections | FlashAttention | Unpack + SwiGLU (FP32) | Fused SwiGLU (BF16) | Decode attention |
| ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 1,024 | 6.250 | 1.049 | 0.257 | 0.794 | 0.234 | 0.013 |
| 4,096 | 27.361 | 4.155 | 4.084 | 2.794 | 0.887 | 0.046 |
| 16,384 | 126.739 | 26.111 | 54.946 | 13.430 | 6.126 | 0.172 |

At 16,384 tokens the previous attention kernel took 108.376 ms in a
separate run with shared K/V input pointers. The current test uses
distinct buffers. Attention remains the largest measured prefill stage.
The four decode projections took 0.153 ms per layer. Vocabulary logits
took 1.199 ms once per prediction.

### Previous 64×16 warm requests against vLLM 0.35.0

Same five-length command and median protocol as below. Replay was off.
All results printed before the process exited with SIGTERM during shutdown.

| Input tokens | YLC first (s) | vLLM first (s) | YLC ms/token | vLLM ms/token | First differing output (1-based) |
| ---: | ---: | ---: | ---: | ---: | ---: |
| 64 | 0.006 | 0.012 | 4.94 | 5.68 | All 32 matched |
| 1,024 | 0.058 | 0.050 | 5.41 | 6.15 | 1 |
| 4,096 | 0.308 | 0.306 | 8.31 | 8.35 | All 32 matched |
| 8,192 | 0.874 | 0.615 | 9.18 | 7.79 | All 32 matched |
| 16,384 | 2.470 | 1.549 | 12.94 | 7.93 | 3 |

At 16,384 tokens first-token latency fell from 6.145 s to 2.470 s.
Compared with the previous YLC run, all 32 IDs matched at 64 tokens.
The other four lengths first diverged at outputs 13, 1, 2 and 10
respectively. These repetitive prompts do not establish model quality.

## Previous Tensor Core prefill with FP32 storage

FlashAttention and Tensor Core projections were enabled. YLC graph replay
was off. No competing compute clients appeared in GPU samples. The command
and timing protocol below apply to both isolated runs.

| Input tokens | YLC first (s) | vLLM first (s) | YLC ms/token | vLLM ms/token | First differing output (1-based) |
| ---: | ---: | ---: | ---: | ---: | ---: |
| 64 | 0.019 | 0.019 | 4.85 | 6.13 | All 32 matched |
| 1,024 | 0.226 | 0.065 | 5.73 | 7.43 | 1 |
| 4,096 | 1.107 | 0.370 | 7.17 | 11.29 | 1 |
| 8,192 | 2.835 | 0.730 | 11.27 | 10.37 | 2 |
| 16,384 | 6.145 | 2.344 | 13.20 | 15.16 | 3 |

YLC reproduced all 160 IDs from the preliminary Tensor Core run. It
diverged from the previous FP32 path at 1,024, 8,192 and 16,384 tokens.
At 16,384 tokens, YLC first-token latency fell from 32.889 s to 6.145 s.
vLLM decode varied from 7.98 to 15.16 ms/token between runs, so the
decode ranking may change on another run.

## Isolated comparison before Tensor Core prefill

The GPU had no compute clients at startup. YLC and vLLM ran sequentially
on the same GPU. Each entry is the median of three requests after one
warmup, with 32 greedy output tokens and EOS stopping disabled.

```sh
PYTHONPATH=examples/qwen build/qwen-env/bin/python -c 'import long_context; long_context.main((64, 1024, 4096, 8192, 16384))'
```

| Input tokens | YLC first (s) | vLLM first (s) | YLC ms/token | vLLM ms/token | First differing output (1-based) |
| ---: | ---: | ---: | ---: | ---: | ---: |
| 64 | 0.036 | 0.015 | 5.91 | 6.05 | All 32 matched |
| 1,024 | 0.544 | 0.055 | 6.14 | 7.34 | 15 |
| 4,096 | 3.094 | 0.304 | 7.49 | 7.21 | 1 |
| 8,192 | 8.889 | 0.629 | 9.21 | 8.33 | All 32 matched |
| 16,384 | 32.889 | 1.573 | 15.26 | 7.98 | 2 |

YLC preserved all 32 greedy IDs from before prefill tuning at every length.
The 8,192-token match includes 31 repetitions of one token. First-token
latency dominated long requests. At 16,384 tokens, measured YLC requests
took 29.5–36.0 s. At 64 tokens they took 0.219–0.459 s. Treat small
differences cautiously. Timing boundaries and precision are described below.

## Split decode before prefill tuning

One block per query head splits the key history across 32 warps. Warp
zero rescales each partial denominator and weighted sum by
`exp(local_max - global_max)` before combining. Different FP32 reduction orders
can change IDs.

Local rerun with packed projections and split decode. Both long prompts
matched all 32 greedy IDs from separate projections and single-warp
attention. The first differences from vLLM remained at tokens 15 and 1.
The 64-token prompt matched all 32 vLLM IDs.

| Input tokens | YLC first (s) | YLC ms/token | vLLM ms/token |
| ---: | ---: | ---: | ---: |
| 64 | 0.028 | 5.78 | 5.85 |
| 1,024 | 0.652 | 6.18 | 6.08 |
| 4,096 | 4.119 | 7.58 | 6.54 |

First-token time regressed at 1,024 tokens. Prefill remains the main
cost at 4,096 tokens.

## Original long-context baseline

Run from the repository root with the local Instruct snapshot, a built YLC,
the tokenizer library and the [benchmark environment](README.md#single-request-benchmark).

```sh
build/qwen-env/bin/python examples/qwen/long_context.py
```

[long_context.py](long_context.py) measures one request at a time. At each
length it resets chat, warms up once and takes the median of three requests.
Repeated color tokens pad a counting instruction to the exact ChatML length.
Each engine generates 32 greedy tokens with EOS stopping disabled. Use these
timings for latency only. The prompt does not test retrieval quality.

NVIDIA RTX PRO 500 Blackwell Laptop GPU, vLLM 0.35.0 with FlashAttention,
checkpoint revision `7ae557604adf67be50417f59c2c2f167def9a775`.

| Input tokens | YLC first (s) | vLLM first (s) | YLC ms/token | vLLM ms/token | First differing output (1-based) |
| ---: | ---: | ---: | ---: | ---: | ---: |
| 1,024 | 0.589 | 0.048 | 25.37 | 6.07 | 15 |
| 4,096 | 4.164 | 0.240 | 82.31 | 6.55 | 1 |
| 8,192 | 12.524 | 0.552 | 158.63 | 6.65 | All 32 matched |
| 16,384 | 41.985 | 1.389 | 310.86 | 7.10 | 2 |

Input IDs matched at every length. Each engine repeated its own output
across runs. Only the 8,192-token case matched across engines, and both
repeated the same token for the last 31 positions. Investigate the first
divergent logits with a shared prefix before attributing differences to
precision. After a mismatch the engines condition on different histories.

First-token time includes prompt processing. YLC timestamps flushed REPL
output after a start marker. vLLM reports request metrics. Decode time is
the first-to-last token interval divided by 31, including any KV growth.
Every input fills a power-of-two cache. The first decode step therefore
includes one YLC cache expansion. For a steady-state comparison, repeat
with 64 fewer input tokens at each length and check the difference.
The timing boundaries differ slightly. Prefix reuse is disabled. In this
baseline YLC used FP32 activations and KV. vLLM used BF16. Both read BF16 weights.

## Remaining bottleneck

[Prefill attention](instruct_kernels.cu) still visits N(N+1)/2 keys per
head. Graph replay targets per-step dispatch and leaves that scan unchanged.

## 1. Fuse projections before recording a graph

[DecoderLoad](QwenWeights.ylc) packs Q/K/V and gate/up by default.
Set `fused` and `fused_mlp` to `false` for separate projections. Packing
saves 72 projection launches across 24 layers. Weight bytes stay the same.

| Group | BF16 weight rows × columns | Output ranges, end exclusive |
| --- | --- | --- |
| Q, K, V | 1,152 × 896 | Q [0,896), K [896,1024), V [1024,1152) |
| Gate, up | 9,728 × 896 | Gate [0,4864), up [4864,9728) |

[Linear](QwenLinear.ylc) returns one allocation per packed group.
Decode borrows contiguous slices. Prefill unpacks QKV with `split_bf`.
SwiGLU consumes packed gate/up rows. Direct plane writes in `linear_batch` slowed prefill in
local trials. [Projection tests](check_projections.cu) cover 1, 7, 8 and 9 rows.

## 2. Replay one decode step

Keep prompt processing, cache growth, history trimming and EOS decisions
outside the graph. Use the existing CUDA driver bindings in `Gpu`. No
PyTorch dependency is needed.

```text
Generation.step
  ensure KV capacity → upload token, position and seed
  → replay [embedding → 24 layers → norm → logits → select]
  → read one ID → update history or stop
```

Set `enabled` in [QwenGraph](QwenGraph.ylc) to `true` to test replay.
The 96-token local check matched eager greedy IDs but showed no reliable
latency gain. Replay defaults to off.

The first one-row step captures the forward pass on a dedicated stream.
Stream-ordered allocations become graph memory nodes. A persistent buffer
holds the token, position, sampling seed and result. The host updates the
inputs before each launch. RoPE, KV writes, attention and sampling read
the new position or seed from device memory.

The REPL loads one model and selection mode per session. KV growth and
reset destroy the executable before freeing the old cache. Capture failure
falls back to eager decoding. Execution failure resets KV storage and
returns an error. [Generation checks](check_instruct.py) compare replay
with eager execution for both greedy and seeded sampling.

## Acceptance checks

- Compare eager, fusion-only, replay-only and combined builds on the same
  inputs. Record first-token latency, decode latency, peak VRAM, capture
  cost and the number of tokens needed to recover that cost.
- Check intermediate projection slices, logits and greedy IDs against eager
  YLC. Repeat seeded sampling within YLC. Include EOS, zero output, reset,
  a second turn, history eviction and cache growth across 64 and 128 rows.
- Run `make -C examples/qwen check memcheck` and the full chat path under
  Compute Sanitizer. Repeat the short `benchmark.py --instruct` and long
  runs. Keep a change only if its gain exceeds run-to-run variation.
