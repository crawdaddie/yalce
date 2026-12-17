"""Imported custom operators survive typed-MIR cache restoration."""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]

with tempfile.TemporaryDirectory(prefix='ylc-operators-') as directory:
    root = Path(directory)
    env = dict(os.environ, XDG_CACHE_HOME=str(root / 'cache'))
    (root / 'Ops.ylc').write_text('let (~>) = fn a b -> a * 10 + b;;\n')
    (root / 'Helpers.ylc').write_text('''
open Ops;
let combine = fn a b -> a ~> b;;
''')
    for mode in ('source', 'miss', 'hit'):
        caller = root / (mode + '.ylc')
        caller.write_text('''
open Helpers;
print `direct={2 ~> 3},nested={combine 4 5}\\n`;
();
''')
        flags = ['--no-cache'] if mode == 'source' else ['--debug-cache']
        result = subprocess.run(
            [ROOT / 'build/ylc', '--base', ROOT, *flags, caller],
            cwd=ROOT, env=env, text=True, capture_output=True, timeout=60)
        assert result.returncode == 0, result.stdout + result.stderr
        assert result.stdout == 'direct=23,nested=45\n', result.stdout + result.stderr
        if mode == 'source':
            continue
        for module in ('Ops', 'Helpers'):
            prefix = f'module-cache {mode} {root / (module + ".ylc")} '
            lines = [line for line in result.stderr.splitlines() if line.startswith(prefix)]
            assert len(lines) == 1, result.stderr
            if mode == 'hit':
                assert 'parse=0 infer=0 mir=0 native=0' in lines[0], result.stderr

print('Cached custom operator imports passed')
