"""Baseline Math semantics for the future typed-module artifact loader."""
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
TIMEOUT = 30
CASES = {
    'int': ('''print `clamp={Math.clamp 0 10 12}\\n`;
print `concrete={Math.ilog10 1000}\\n`;
''', ('clamp=10', 'concrete=3')),
    'double': ('''print `clamp={Math.clamp 0. 1. 2. == 1.}\\n`;
print `constant={Math.PI > 3.}\\n`;
print `extern={Math.sqrt 9. == 3.}\\n`;
''', ('clamp=True', 'constant=True', 'extern=True')),
    'array': ('''let data = [|1, 2, 3|];
let shuffled = Math.shuffle_ip data;
print `size={array_size shuffled == 3}\\n`;
print `sum={shuffled[0] + shuffled[1] + shuffled[2] == 6}\\n`;
''', ('size=True', 'sum=True')),
}

with tempfile.TemporaryDirectory(prefix='ylc-math-import-') as directory:
    for name, (body, expected) in CASES.items():
        path = Path(directory) / f'{name}.ylc'
        path.write_text('import std/Math;\n' + body)
        result = subprocess.run(
            [str(ROOT / 'build/ylc'), '--no-cache', '--base', str(ROOT), str(path)],
            cwd=ROOT, capture_output=True, text=True, timeout=TIMEOUT)
        output = result.stdout + result.stderr
        assert result.returncode == 0, output
        for line in expected:
            assert line in result.stdout.splitlines(), output

print('Math import baseline passed; module cache not exercised')
