#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
python3 - <<'PY'
from pathlib import Path
import re
import subprocess
import tempfile

root = Path.cwd()
source = (root / 'loadqwen.ylc').read_text()
source = source.replace('"libs/hf_tokenizer/target/release/libhf_tokenizer.so"',
                        '"' + str(root / 'libs/hf_tokenizer/target/release/libhf_tokenizer.so') + '"')
with tempfile.TemporaryDirectory() as directory:
    for limit, eos in [(16, 151643), (0, 151643), (4, 358)]:
        case = re.sub(r'let eos_token_id = \d+;', f'let eos_token_id = {eos};', source, count=1)
        path = Path(directory) / 'generation.ylc'
        path.write_text(case)
        session = f'chat_n {limit} "blah blah blah...";\n%quit\n'
        result = subprocess.run([str(root / 'build/ylc'), '-i', str(path)],
                                input=session, capture_output=True, text=True, timeout=180)
        assert result.returncode == 0, result.stdout + result.stderr
        assert '\x1b_G' not in result.stdout, 'Plots must stay disabled'
        steps = re.findall(r'^token (\d+)/(\d+): (\d+)$', result.stdout, re.M)
        if limit == 16:
            assert len(steps) == limit, result.stdout
            assert steps[0][2] == '358', result.stdout
            assert [int(step[0]) for step in steps] == list(range(1, limit + 1))
            assert 'generated text: " I\'m not sure if this is the right place to ask this question, but"' in result.stdout, result.stdout
        else:
            assert not steps, result.stdout
            assert 'generated text: ""' in result.stdout, result.stdout
        print(f'Generation passed: limit={limit}, EOS={eos}')
    # Multi-turn reuses state; long input grows tokenizer storage.
    path = Path(directory) / 'multi.ylc'
    path.write_text(source)
    session = ('chat_n 4 "blah blah blah...";\n'
               'chat_n 4 " what next?";\n'
               'chat_n 0 "hello " ;\n'
               f'chat_n 0 "{"hello " * 300}";\n'
               'print "after\\n";\n%quit\n')
    result = subprocess.run([str(root / 'build/ylc'), '-i', str(path)],
                            input=session, capture_output=True, text=True, timeout=180)
    assert result.returncode == 0, result.stdout + result.stderr
    assert 'after' in result.stdout, result.stdout
    steps = re.findall(r'^token (\d+)/(\d+): (\d+)$', result.stdout, re.M)
    assert [int(step[2]) for step in steps[:4]] == [358, 2776, 537, 2704], result.stdout
    assert len(steps) == 8, result.stdout
    print('Multi-turn and long-input generation passed')
PY
