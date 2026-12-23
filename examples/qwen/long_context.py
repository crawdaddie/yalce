"""Warm single-request Qwen Instruct timings. Run from the repository root."""
import re
import subprocess
from pathlib import Path
from statistics import median
from tempfile import TemporaryDirectory
from time import perf_counter

from tokenizers import Tokenizer

from benchmark import RUNS

ROOT = Path(__file__).parent
LENGTHS = (1024, 4096, 8192, 16384)
OUTPUT = 32


def report(engine, length, samples):
    ids = samples[0][2]
    assert len(ids) == OUTPUT and all(s[2] == ids for s in samples)
    first = median(s[0] for s in samples)
    gap = median(s[1] for s in samples) / (OUTPUT - 1)
    print(f"{engine} {length} first={first:.3f}s decode={gap*1000:.2f}ms/token {ids}", flush=True)
    return ids


def ylc(prompt, length):
    # Keep module-relative tokenizer paths valid in the temporary benchmark copy.
    with TemporaryDirectory(dir="build") as directory:
        for module in ROOT.glob("Qwen*.ylc"):
            source = module.read_text()
            if module.stem == "QwenOutput":
                source = re.sub(r"let temperature = [\d.]+;", "let temperature = 0.0;", source)
            if module.stem == "QwenGeneration":
                source = source.replace("next == eos || next == end_of_text_token_id", "false")
                source = source.replace("let prompt_total = length[0];",
                                        'let prompt_total = length[0]; print `rows {prompt_total}\\n`;')
            (Path(directory) / module.name).write_text(source)
        source = (ROOT / "loadqwen_instruct.ylc").read_text()
        script = Path(directory) / "long.ylc"
        text = Path(directory) / "prompt.txt"
        text.write_text(prompt)
        script.write_text(source + f'\nlet raw = read_text "{text}";\n'
                          'let bench_prompt = from_cstr (strlen (cstr raw)) (cstr raw);\n')
        loop = (f'for i = 0 .. {RUNS + 1} in (reset_chat (); print "begin\\n"; '
                f'let _ = chat_n {OUTPUT} bench_prompt; ());\n%quit\n')
        with subprocess.Popen(["stdbuf", "-oL", "./build/ylc", "-i", str(script)],
                              stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True) as proc:
            proc.stdin.write(loop)
            proc.stdin.close()
            samples = []
            for line in proc.stdout:
                if line == "begin\n":
                    start = perf_counter()
                    ids = []
                    rows = None
                elif line.startswith("rows "):
                    rows = int(line.split()[1])
                elif line.startswith("token "):
                    last = perf_counter()
                    if not ids:
                        first = last
                    ids.append(int(line.split()[-1]))
                elif line.startswith("generated text:"):
                    assert rows == length and len(ids) == OUTPUT, (rows, ids)
                    samples.append((first - start, last - first, ids))
                    print(length, len(samples), round(last - start, 3), flush=True)
                elif "failed" in line or "CUDA status" in line:
                    raise RuntimeError(line)
            assert proc.wait() == 0 and len(samples) == RUNS + 1
    return report("YLC", length, samples[1:])


def main(lengths=LENGTHS):
    source = (ROOT / "loadqwen_instruct.ylc").read_text() + (ROOT / "QwenGeneration.ylc").read_text()

    def setting(name):
        return re.search(rf'^ *let {name} = "(.+)";$', source, re.M)[1].replace(r"\n", "\n")

    path = setting("instruct_snapshot")
    tokenizer = Tokenizer.from_file(f"{path}/tokenizer.json")
    prefix = setting("system_text") + setting("user_prefix")
    suffix = setting("assistant_suffix")
    question = " Ignore the preceding colors. Count from one to one hundred."
    prompts = {}
    actual = {}
    for length in lengths:
        padding = length - len(tokenizer.encode(prefix + question + suffix).ids)
        prompt = " red" * padding + question
        chat = prefix + prompt + suffix
        assert len(tokenizer.encode(chat).ids) == length
        prompts[length] = chat
        actual[length] = ylc(prompt, length)

    import vllm

    model = vllm.LLM(model=path, max_model_len=max(lengths) + OUTPUT, max_num_seqs=1,
                     enable_prefix_caching=False, disable_log_stats=False,
                     generation_config="vllm", gpu_memory_utilization=0.65)
    params = vllm.SamplingParams(temperature=0, max_tokens=OUTPUT, ignore_eos=True)
    for length, chat in prompts.items():
        samples = []
        for _ in range(RUNS + 1):
            result = model.generate([chat], params, use_tqdm=False)[0]
            assert result.prompt_token_ids == tokenizer.encode(chat).ids
            stats = result.metrics
            samples.append((stats.first_token_latency, stats.last_token_ts - stats.first_token_ts,
                            list(result.outputs[0].token_ids)))
        ids = report(f"vLLM {vllm.__version__}", length, samples[1:])
        # Only the first mismatch compares predictions with an identical history.
        for index, (ylc_id, vllm_id) in enumerate(zip(actual[length], ids), 1):
            if ylc_id != vllm_id:
                print(f"First difference at token {index}: YLC {ylc_id}, vLLM {vllm_id}")
                break
        else:
            print(f"All {OUTPUT} IDs matched")


if __name__ == "__main__":
    main()
