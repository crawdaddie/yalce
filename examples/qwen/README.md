# Qwen inference scaffold

`loadqwen.ylc` contains the CUDA kernels and a complete FP32 forward pass for
Qwen2.5-0.5B: 24 decoder blocks, final RMSNorm, tied output projection, and
greedy generation. Checkpoint weights remain BF16.

```text
Tokens → embedding → 24 × decoder → final RMSNorm → tied logits → argmax

Decoder:
input ────────────────┐
  → norm → Q/K/V     │
  → RoPE(Q,K)        │
  → causal GQA → O → + ─────────────────┐
                    → norm             │
                    → SiLU(gate) * up  │
                    → down ─────────── + → output
```

## Run and verify

From the repository root:

```sh
./build/ylc -i loadqwen.ylc
make -C examples/qwen check
make -C examples/qwen memcheck
bash test/test_qwen_plots.sh
bash test/test_json_strings.sh
bash test/test_qwen_generation.sh
```

Requires CUDA, gnuplot with `kittycairo`, a Kitty-compatible terminal, and the
local checkpoint/tokenizer. The optional reference check requires NumPy and
snapshots from a run with plot taps enabled. For a changed prompt, pass its IDs with `--tokens`.

At the REPL, call:

```ocaml
chat "what is the capital of France?";
chat "Tell me about the moon.";
```

Loading initializes the model without generating text. Each call starts a fresh
prompt and prints its continuation; conversation history is not retained.
Model resources stay alive until the process exits (`%quit`).
Set `max_new_tokens` at the top of `loadqwen.ylc`. Generation stops at that
limit (default 16) or `eos_token_id`. Zero tokens returns empty text. Decoding
the continuation together preserves UTF-8 characters split across tokens.

The regression prompt `blah blah blah...` produces ` I'm not sure if this is the right place to ask
this question, but` (including the leading space). Each call processes the
prompt once, then feeds one token per step. Each layer caches rotated keys
and unrotated values in FP32 for that call.

## Single-request benchmark

Run from the repository root with the local checkpoint and a built YLC.

```sh
uv venv --python 3.12 build/qwen-env
uv pip install --python build/qwen-env/bin/python vllm==0.35.0
build/qwen-env/bin/python examples/qwen/benchmark.py
```

The benchmark runs YLC first, then vLLM with prefix reuse disabled. Each
engine warms up once and generates 16 greedy tokens three times. All YLC
calls share one REPL loop so compilation happens during warmup. It reports
median request time including prompt processing and decoding, and checks
every output ID. YLC uses FP32 activations and vLLM uses BF16. Other prompts
can diverge due to rounding.

## Correctness checks

Kernel tests extract CUDA directly from `loadqwen.ylc`. They check tail blocks,
BF16 conversion, norm, biased/unbiased projection, RoPE, causal grouped attention,
stable softmax, SwiGLU, residual addition, and argmax tie-breaking against CPU
references. Tests include one-token attention, fractional probabilities, large
scores, and negative gates. CUDA memcheck checks their accesses.

`check_forward.py` independently computes all 24 blocks from the checkpoint in
NumPy. It compares every saved first-block boundary, final normalization, and
all last-position logits, then checks the winning token. Kernel tolerances are
`2e-4 + 2e-4*abs(reference)`; accumulated model tolerances are
`5e-4 + 5e-4*abs(reference)`. Nonfinite values fail.

## Pipeline and ownership

Every stage takes parameters first and calculation last:

```ocaml
ids
|> Generation.run m weights embedding norm tokenizer max_new_tokens eos_token_id
```

Inside `Decoder.calculate`, attention, output projection, residuals, and MLP
are also composed with `|>`. Calculations contain a device buffer, row count,
width, and precision. Q/K/V temporarily use a three-calculation record.
`None` propagates; CUDA failures terminate the demo with a nonzero status.
Stages consume inputs. Residual copies remain alive until addition. Weights stay
resident across calls. GPU allocations, kernels, copies and frees run in
default stream order. Reading the chosen token waits for the result.

Plot taps are currently commented out. They use `libs/Gnuplot/Gnuplot` and
display inline in the terminal when uncommented. The first
block shows feature traces and full activation heatmaps at each boundary; later
blocks run without plots. Final normalization is plotted too. Plot taps borrow
their inputs. FP32 snapshots and final logits remain in `build/qwen/plots/` for
verification. Colour scales are independent between figures.

## Remaining work

- Make checkpoint configuration dynamic. Head width, KV width, intermediate
  width, block count, epsilon, and theta currently target this checkpoint.
- Harden loader bounds/dtype validation, full 64-bit header handling, and
  context/module cleanup. Check original embedding-upload failures earlier.
- Compile CUDA once per module instead of once per entry point.
- Tile prompt projections and avoid quadratic prompt attention buffers.

GPU/toolkit paths and `compute_120` are fixed in the demo. Test builds accept
`CUDA` and `ARCH` overrides; `make -C examples/qwen ptx` exports the inline source
as PTX.

Architecture references: [checkpoint configuration](https://huggingface.co/Qwen/Qwen2.5-0.5B/blob/main/config.json)
and [Qwen2 forward implementation](https://raw.githubusercontent.com/huggingface/transformers/v4.45.2/src/transformers/models/qwen2/modeling_qwen2.py).
