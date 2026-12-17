"""Cached inline namespaces retain nested exports and shared mutable storage."""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
EXPECTED = ['bank-init', 'inner-init', 'before=2', 'step=4', 'shared=4,4']

with tempfile.TemporaryDirectory(prefix='ylc-namespaces-') as directory:
    root = Path(directory)
    env = dict(os.environ, XDG_CACHE_HOME=str(root / 'cache'))
    (root / 'Counters.ylc').write_text('''
let Bank = module () ->
  print "bank-init\\n";
  let state = [|1|];
  let Inner = module () ->
    print "inner-init\\n";
    let scale = 2;
    let read = fn () -> state[0] * scale;;
  ;
  let step = fn () ->
    state[0] := state[0] + 1;
    Inner.read ()
  ;;
;
''')
    (root / 'Helpers.ylc').write_text('''
open Counters;
let read = fn () -> Bank.Inner.read ();;
let advance = fn () -> Bank.step ();;
''')

    def run(name, flags):
        caller = root / (name + '.ylc')
        caller.write_text('''
let padding = [|99., 100.|];
import Helpers;
import Counters;
print `before={Helpers.read ()}\\n`;
print `step={Helpers.advance ()}\\n`;
print `shared={Counters.Bank.Inner.read ()},{Helpers.Bank.Inner.read ()}\\n`;
();
''')
        result = subprocess.run(
            [ROOT / 'build/ylc', '--base', ROOT, *flags, caller],
            cwd=ROOT, env=env, text=True, capture_output=True, timeout=60)
        assert result.returncode == 0, result.stdout + result.stderr
        assert result.stdout.splitlines() == EXPECTED, result.stdout + result.stderr
        return result

    run('source', ['--no-cache'])
    for status in ('miss', 'hit'):
        result = run(status, ['--debug-cache'])
        for module in ('Counters', 'Helpers'):
            prefix = f'module-cache {status} {root / (module + ".ylc")} '
            lines = [line for line in result.stderr.splitlines() if line.startswith(prefix)]
            assert len(lines) == 1, result.stderr
            if status == 'hit':
                assert 'parse=0 infer=0 mir=0 native=0' in lines[0], result.stderr

print('Nested namespace exports and shared storage passed')
