"""Unsupported generic module exports retain source compilation semantics."""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
FIXTURES = ROOT / 'test/fixtures/module_cache'
TIMEOUT = 30
EXPECTED = ['helpers initialized', 'math=True', 'choose=True',
            'array=True', 'list=True', 'caller=True']

with tempfile.TemporaryDirectory(prefix='ylc-nested-generics-') as directory:
    # These AST-backed exports fall back to source on every run.
    for name in ('integers', 'doubles', 'conversion'):
        for flags in (['--no-cache'], ['--debug-cache'], ['--debug-cache']):
            result = subprocess.run(
                [str(ROOT / 'build/ylc'), *flags, '--base', str(ROOT),
                 str(FIXTURES / f'{name}.ylc')],
                cwd=ROOT, env=dict(os.environ, XDG_CACHE_HOME=directory),
                capture_output=True, text=True, timeout=TIMEOUT)
            output = result.stdout + result.stderr
            assert result.returncode == 0, output
            assert result.stdout.splitlines() == EXPECTED, output
            assert not any(line.startswith('cache ') for line in result.stderr.splitlines()), output
            assert not (Path(directory) / 'ylc/jit').exists()

print('Nested generic source fallback passed')
