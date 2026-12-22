"""Dynamic IDs must agree across compiled modules and JIT submissions."""
import os
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
with tempfile.TemporaryDirectory() as tmp:
    env = dict(os.environ, XDG_CACHE_HOME=tmp)
    owner = Path(tmp) / 'Boxes.ylc'
    owner.write_text('''
open std/Dynamics;
let make = fn n: (Int) -> Dynamic (note: n, amp: 0.5);;
let read = fn box -> (read_or box (note: 0, amp: 0.)).note;;
''')
    caller = Path(tmp) / 'use.ylc'
    caller.write_text(r'''
open std/Dynamics;
import Boxes;
let box = Boxes.make 60;
let saved = read_or box (note: 0, amp: 0.);
let rejected = box := (pitch: 1, amp: 1.);
let changed = box := (note: 62, amp: 1.);
let ok = saved.note == 60 && rejected == false && changed && Boxes.read box == 62;
print `ok={ok}\n`;
''')

    def run(*args, lines=''):
        result = subprocess.run([root / 'build/ylc', '--base', root, '--verify-ir', *args],
                                env=env, input=lines, text=True, capture_output=True,
                                timeout=60)
        assert result.returncode == 0, result.stderr
        return result.stdout + result.stderr

    for status in ('miss', 'hit'):
        output = run('--debug-cache', caller)
        assert 'ok=True' in output and f'module-cache {status} {owner}' in output, output

    exe = Path(tmp) / 'use'
    run('--exe', '-o', exe, caller)
    assert subprocess.check_output([exe], text=True).strip() == 'ok=True'

    output = run('-i', lines='open std/Dynamics\nlet box = Dynamic 41\n'
                             'box := 42\nread_or box 0\n%quit\n')
    assert 'Int: 42' in output, output

    ir = run('--dump-ir', '--no-cache', caller)
    assert '@__ylc_intern_type(' in ir
    assert '@strcmp(' not in ir
