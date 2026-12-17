"""Exercise script -> helper -> stdlib before adding module artifact reuse."""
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
    # Callers share a cache; each still has its own whole-script object.
    for name in ('integers', 'doubles', 'conversion'):
        for flags, events in ((['--no-cache'], []), (['--debug-cache'], ['miss', 'stored']),
                              (['--debug-cache'], ['hit'])):
            result = subprocess.run(
                [str(ROOT / 'build/ylc'), *flags, '--base', str(ROOT),
                 str(FIXTURES / f'{name}.ylc')],
                cwd=ROOT, env=dict(os.environ, XDG_CACHE_HOME=directory),
                capture_output=True, text=True, timeout=TIMEOUT)
            output = result.stdout + result.stderr
            assert result.returncode == 0, output
            assert result.stdout.splitlines() == EXPECTED, output
            actual = [line.split()[1] for line in result.stderr.splitlines()
                      if line.startswith('cache ')]
            assert actual == events, output

print('Nested generic imports passed; independent module reuse remains untested')
