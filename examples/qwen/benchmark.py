"""Run from the repository root with vLLM installed."""
import re
import subprocess
import sys
from statistics import median
from time import perf_counter

PROMPT = "blah blah blah..."
TOKENS = 16
RUNS = 3


def measure(name, generate):
    expected = generate()  # Exclude loading and warmup.
    if len(expected) != TOKENS:
        raise RuntimeError(f"{name} returned {expected}")

    times = []
    for _ in range(RUNS):
        start = perf_counter()
        ids = generate()
        times.append(perf_counter() - start)
        if ids != expected:
            raise RuntimeError(f"{name} changed tokens: {ids}")

    seconds = median(times)
    print(f"{name}: {seconds:.3f} s, {TOKENS / seconds:.2f} tokens/s, {expected}", flush=True)
    return expected


def run_ylc():
    with subprocess.Popen(
        ["stdbuf", "-oL", "./build/ylc", "-i", "loadqwen.ylc"],
        stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True,
    ) as process:
        # Compile one REPL expression so only warmup pays for compilation.
        loop = f'for i = 0 .. {RUNS + 1} in (let _ = chat "{PROMPT}"; ());'
        print(loop, "%quit", sep="\n", file=process.stdin, flush=True)

        def read_request():
            ids = []
            for line in process.stdout:
                if match := re.match(r"token \d+/\d+: (\d+)", line):
                    ids.append(int(match[1]))
                if line.startswith("generated text:"):
                    return ids
                if "CUDA status" in line or "failed" in line or "None: None" in line:
                    raise RuntimeError(line)
            raise RuntimeError("YLC exited during generation")

        return measure("YLC", read_request)


def run_vllm():
    import vllm

    model = vllm.LLM(model="./Qwen2.5-0.5B", max_model_len=256, max_num_seqs=1,
                     enable_prefix_caching=False, generation_config="vllm")
    params = vllm.SamplingParams(temperature=0, max_tokens=TOKENS)

    def generate():
        result = model.generate([PROMPT], params, use_tqdm=False)
        return list(result[0].outputs[0].token_ids)

    return measure(f"vLLM {vllm.__version__}", generate)


if __name__ == "__main__":
    if sys.argv[1:] == ["--instruct"]:
        from long_context import main

        main((64,))
        sys.exit()

    actual = run_ylc()
    reference = run_vllm()
    if actual != reference:
        raise SystemExit("Greedy token IDs differ")
    print("Greedy token IDs match")
