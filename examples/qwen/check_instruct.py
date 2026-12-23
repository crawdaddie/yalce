"""Run from the repository root with the local Instruct checkpoint."""
import re
import subprocess
from pathlib import Path
from tempfile import TemporaryDirectory

ROOT = Path(__file__).parent
ENTRY = "loadqwen_instruct.ylc"


def run(script, session, expected_output=""):
    result = subprocess.run(["build/ylc", "-i", script], input=session + "%quit\n",
                            capture_output=True, text=True, timeout=60)
    assert result.returncode == 0, result.stderr + result.stdout
    assert result.stdout.count("generated text:") == session.count("chat_n "), result.stdout
    assert expected_output in result.stdout, result.stdout
    assert "CUDA status" not in result.stdout, result.stdout
    return re.findall(r"^token \d+/\d+: (\d+)$", result.stdout, re.M)


def main():
    # Cross both cache boundaries, then evict the earlier turns.
    session = ('chat_n 0 "Hello";\n'
               f'chat_n 4 "{" red" * 50}";\n'
               f'chat_n 4 "{" green" * 50}";\n'
               f'chat_n 4 "{" blue" * 110}";\n'
               'reset_chat ();\nchat_n 2 "Hello";\n')
    with TemporaryDirectory(dir="build") as directory:
        path = Path(directory)
        for module in ROOT.glob("*.ylc"):
            source = module.read_text().replace("let context_window = 32768;", "let context_window = 192;")
            (path / module.name).write_text(source)
        script = path / ENTRY
        sampled = run(script, session)
        graph = path / "QwenGraph.ylc"
        eager = graph.read_text()
        replay = eager.replace("let enabled = false;", "let enabled = true;")
        replay = replay.replace("let state = [|", 'print "replay launched\\n"; let state = [|')
        graph.write_text(replay)
        assert sampled and sampled == run(script, session, "replay launched")

        output = path / "QwenOutput.ylc"
        output.write_text(output.read_text().replace("let temperature = 0.7;", "let temperature = 0.0;"))
        packed = run(script, session, "replay launched")
        graph.write_text(eager)
        assert packed and packed == run(script, session)
        weights = path / "QwenWeights.ylc"
        weights.write_text(re.sub(r"(let fused(?:_mlp)? = )true;", r"\1false;", weights.read_text()))
        assert packed and packed == run(script, session)

        # Stop on the first greedy token after reset.
        prompt = 'chat_n 1 "Hello";\n'
        first, = run(script, prompt)
        script.write_text(re.sub(r"let eos_token_id = \d+;", f"let eos_token_id = {first};", script.read_text()))
        assert not run(script, prompt)


if __name__ == "__main__":
    main()
