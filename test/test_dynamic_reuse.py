"""Count Double boxes in the playback pipeline after the first event."""
import os
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
with tempfile.TemporaryDirectory() as tmp:
    path = Path(tmp)
    library = path / 'probe.so'
    probe = path / 'probe.c'
    probe.write_text('''
#include "lang/runtime/ylc_stdlib.h"
extern void *__libc_malloc(size_t);
static int boxes;
void *malloc(size_t size) {
  if (size == sizeof(YlcRcHeader) + sizeof(double)) {
    boxes++;
  }
  return __libc_malloc(size);
}
int box_count(void) { return boxes; }
''')
    subprocess.run(['cc', '-shared', '-fPIC', '-I', root, probe, '-o', library],
                   check=True)
    source = path / 'reuse.ylc'
    source.write_text(r'''
open Patterns;
let box_count = extern fn () -> Int;
let check = fn () ->
  let total = [|0.|];
  let events = every [0.25,] |> bpm_ctx 120.
    |> pbind "amp" (every [0.5, 1.5])
    |> for_each (fn (ctx, _) -> total[0] := total[0] + prop "amp" 0. ctx.plist)
    |> scale_dur;
  events ();
  let before = box_count ();
  for i = 0 .. 1000 in (events (); ());
  box_count () == before && total[0] == 1000.5
;;
print `reuse={check ()}\n`;
''')
    env = dict(os.environ, LD_PRELOAD=str(library), XDG_CACHE_HOME=tmp)
    for mode in ('--no-cache', '--cache', '--cache'):
        result = subprocess.run([root / 'build/ylc', '--base', root, mode,
                                 '--verify-ir', source], env=env, text=True,
                                capture_output=True, timeout=60)
        assert result.returncode == 0 and result.stdout.strip() == 'reuse=True', (
            mode, result.stdout, result.stderr)
