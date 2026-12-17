"""Measure fresh-process Math startup; verify output and imported-stage counts."""
import argparse
from collections import Counter
from datetime import datetime, timezone
from hashlib import sha256
import json
import os
from pathlib import Path
import platform
import shutil
import statistics
import subprocess
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]
TIMEOUT = 60
MODES = ('source', 'empty', 'warm')
STAGES = ('parse', 'infer', 'mir', 'native')
WORKLOADS = {
    'integer': ('''import std/Math;
let data = array_fill 512 (fn i -> Math.clamp 0 100 (i * 3));
let total = [|0|];
for i = 0 .. array_size data in (total[0] := total[0] + data[i]);
print `checksum={total[0]}\\n`; ()
''', 'checksum=49483\n'),
    'double': ('''let offset = [|0.25|];
import std/Math;
let data = array_fill 512 (fn i -> Math.sin (Double i));
let total = [|0.|];
for i = 0 .. array_size data in (
  let value = Math.clamp (-0.5) 0.5 (data[i]);
  total[0] := total[0] + Math.normalize (-1.) 1. value
);
print `valid={total[0] > 250. && total[0] < 265. && offset[0] == 0.25}\\n`; ()
''', 'valid=True\n'),
    'callback': ('''let calls = [|0|];
import std/Math;
let count = fn () -> (calls[0] := calls[0] + 1; ());;
for i = 0 .. 64 in (Math.chance 1. count);
let data = Math.shuffle 64;
let total = [|0|];
for i = 0 .. array_size data in (total[0] := total[0] + data[i]);
print `calls={calls[0]} sum={total[0]}\\n`; ()
''', 'calls=64 sum=2016\n'),
}


def summarize(samples):
    quartiles = statistics.quantiles(samples, n=4, method='inclusive')
    return dict(median_ms=statistics.median(samples), min_ms=min(samples),
                p25_ms=quartiles[0], p75_ms=quartiles[2], max_ms=max(samples))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--rounds', type=int, default=15)
    parser.add_argument('--cpu', type=int)
    parser.add_argument('--opt', choices=('O0', 'O3'), default='O3')
    parser.add_argument('--output', type=Path)
    args = parser.parse_args()
    if args.rounds < 2:
        parser.error('--rounds must be at least 2')
    if args.cpu is not None:
        os.sched_setaffinity(0, {args.cpu})

    binary = ROOT / 'build/ylc'
    flags = ['--base', str(ROOT), '-' + args.opt]
    samples = {name: {mode: [] for mode in MODES} for name in WORKLOADS}
    counters = {mode: Counter() for mode in MODES}
    with tempfile.TemporaryDirectory(prefix='ylc-module-bench-') as directory:
        root = Path(directory)
        paths = {}
        for name, (source, _) in WORKLOADS.items():
            paths[name] = root / (name + '.ylc')
            paths[name].write_text(source)

        def run(path, expected, mode):
            cache = root / ('warm' if mode == 'warm' else 'empty')
            if mode == 'empty':
                shutil.rmtree(cache, ignore_errors=True)
            env = dict(os.environ, XDG_CACHE_HOME=str(cache))
            env.pop('YLC_MODULE_CACHE', None)
            cache_flags = ['--no-cache'] if mode == 'source' else ['--debug-cache']
            start = time.perf_counter_ns()
            result = subprocess.run([str(binary), *flags, *cache_flags, str(path)], cwd=ROOT,
                                    env=env, capture_output=True, text=True,
                                    timeout=TIMEOUT)
            elapsed = (time.perf_counter_ns() - start) / 1_000_000
            assert result.returncode == 0, result.stderr
            assert result.stdout == expected, (path, result.stdout, result.stderr)
            if mode == 'source':
                assert 'module-cache' not in result.stderr, result.stderr
                return elapsed, Counter()
            status = 'hit' if mode == 'warm' else 'miss'
            lines = [line for line in result.stderr.splitlines()
                     if line.startswith(('module-cache hit ', 'module-cache miss '))]
            assert len(lines) == 1 and lines[0].startswith('module-cache ' + status), result.stderr
            fields = (field.partition('=') for field in lines[0].split())
            stages = Counter({stage: int(value) for stage, _, value in fields
                              if stage in STAGES})
            assert set(stages) == set(STAGES), result.stderr
            assert all(value == (mode == 'empty') for value in stages.values()), result.stderr
            return elapsed, stages

        # A fourth caller primes the shared artifact before any measured caller.
        producer = root / 'producer.ylc'
        producer.write_text('import std/Math; ()')
        run(producer, '', 'empty')
        shutil.copytree(root / 'empty', root / 'warm')
        for name, (_, expected) in WORKLOADS.items():
            for mode in MODES:
                run(paths[name], expected, mode)

        # Rotate mode order to distribute drift; every sample is a fresh process.
        for round_index in range(args.rounds):
            for index, (name, (_, expected)) in enumerate(WORKLOADS.items()):
                shift = (round_index + index) % len(MODES)
                for mode in MODES[shift:] + MODES[:shift]:
                    elapsed, stages = run(paths[name], expected, mode)
                    samples[name][mode].append(elapsed)
                    counters[mode].update(stages)
        bundles = list((root / 'warm/ylc/modules').iterdir())
        assert len(bundles) == 1, bundles
        sizes = {path.name: path.stat().st_size for path in bundles[0].iterdir()}

    report = dict(
        utc=datetime.now(timezone.utc).isoformat(), platform=platform.platform(),
        affinity=sorted(os.sched_getaffinity(0)) if hasattr(os, 'sched_getaffinity') else None,
        binary_sha256=sha256(binary.read_bytes()).hexdigest(),
        math_sha256=sha256((ROOT / 'std/Math.ylc').read_bytes()).hexdigest(),
        flags=flags, perceus_rc='default enabled', whole_script_cache=False,
        rounds=args.rounds, warmups_per_mode=1, bundle_bytes=sizes,
        outputs={name: expected for name, (_, expected) in WORKLOADS.items()},
        stage_counts=counters, samples_ms=samples,
        summary={name: {mode: summarize(values) for mode, values in modes.items()}
                 for name, modes in samples.items()})
    rendered = json.dumps(report, indent=2) + '\n'
    if args.output:
        args.output.write_text(rendered)
    print(rendered, end='')


if __name__ == '__main__':
    main()
