"""Median CPU time in ns/op on Linux (clock ticks are microseconds)."""
import os
import statistics
import subprocess
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SIZES = (4, 8, 16, 64, 128, 129, 192, 224, 256, 512)
READS = 256000
WRITES = 4096
INSERTS = 256
SAMPLES = 5
NAMES = "freq amp dur note pan attack release gate".split()
KEYS = NAMES + [f"param{i}" for i in range(len(NAMES), max(SIZES))]
SOURCE = r'''
open std/Maps;
open std/Dynamics;
let clock = extern fn () -> Uint64;
let keys = [|KEYS|];
let fill = fn i map ->
  if i == 0 then map else fill (i - 1) (MAP.add (keys[i - 1]) (Dynamic i) map)
;;
let run = fn size ->
  let map = fill size (MAP.empty ());
  let sum = [|0|];
  let start = clock ();
  for i = 0 .. READS in (
    match MAP.get (keys[i % size]) map with
    | Some v -> sum[0] := sum[0] + (read_or v 0)
    | None -> sum[0] := 0
  );
  let reads = clock () - start;
  let before = clock ();
  for i = 0 .. WRITES in (
    let key = keys[i % size];
    let updated = MAP.add key (Dynamic i) map;
    match MAP.get key updated with
    | Some v -> sum[0] := sum[0] + (read_or v 0)
    | None -> sum[0] := 0
  );
  let writes = clock () - before;
  let begin = clock ();
  for i = 0 .. INSERTS in (
    let grown = MAP.add "extra" (Dynamic i) map;
    match MAP.get "extra" grown with
    | Some v -> sum[0] := sum[0] + (read_or v 0)
    | None -> sum[0] := 0
  );
  let grow = clock () - begin;
  print `{reads} {writes} {grow} {sum[0]}\n`
;;
'''

with tempfile.TemporaryDirectory() as tmp:
    path = Path(tmp) / 'maps.ylc'
    print('map,keys,hit_ns,replace_and_read_ns,insert_and_read_ns')
    for name in ('Assoc', 'HAMT', 'SmallMap'):
        src = SOURCE.replace('MAP', name).replace('KEYS', ', '.join(f'"{k}"' for k in KEYS))
        src = src.replace('READS', str(READS)).replace('WRITES', str(WRITES))
        src = src.replace("INSERTS", str(INSERTS))
        path.write_text(src + ''.join(f'run {n};\n' for n in SIZES))
        samples = {n: [] for n in SIZES}
        for _ in range(SAMPLES):
            out = subprocess.check_output(
                [ROOT / 'build/ylc', '-O3', '--verify-ir', path], cwd=ROOT,
                env=dict(os.environ, YLC_BASE_DIR=str(ROOT)), text=True)
            for n, line in zip(SIZES, out.splitlines(), strict=True):
                read, write, grow, total = map(int, line.split())
                cycles, rest = divmod(READS, n)
                assert total == (cycles*n*(n+1) + rest*(rest+1) + WRITES*(WRITES-1) + INSERTS*(INSERTS-1)) // 2
                samples[n].append((read * 1000 / READS, write * 1000 / WRITES, grow * 1000 / INSERTS))
        for n, values in samples.items():
            hit, update, grow = map(statistics.median, zip(*values))
            print(f'{name},{n},{hit:.1f},{update:.1f},{grow:.1f}')
