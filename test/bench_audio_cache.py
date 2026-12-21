"""Measure fresh-process audio startup without devices or scheduled playback."""
import argparse
from datetime import datetime, timezone
import hashlib
import json
import os
from pathlib import Path
import platform
import re
import shutil
import statistics
import subprocess
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]
MODES = ('source', 'cold', 'warm')
OWNERS = ('std/Math.ylc', 'libs/audio_jit/DSP_common.ylc',
          'libs/audio_jit/Task.ylc', 'libs/audio_jit/DSP.ylc',
          'libs/audio_jit/Timezone.ylc')
TIMEOUT = 120
HELPER = r'''
#include "libs/engine/engine_core.h"
#include <assert.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

enum { SAMPLE_RATE = 48000, RENDER_FRAMES = 32 };
static unsigned initializations, renders, schedules;

int init_audio(void) {
  initializations++;
  init_ctx();
  get_audio_ctx()->sample_rate = SAMPLE_RATE;
  get_audio_ctx()->spf = 1. / SAMPLE_RATE;
  return 0;
}

int bench_render(NodeRef node) {
  NodeRef buffer = render_to_buf(RENDER_FRAMES, node);
  assert(buffer && buffer->output.layout == 2);
  for (int i = 0; i < RENDER_FRAMES * buffer->output.layout; i++) {
    assert(isfinite(buffer->output.buf[i]));
    assert(fabs(buffer->output.buf[i]) < 1e-12);
  }
  renders++;
  return 0;
}

// Render the initial bus, but keep playback and scheduled callbacks inactive.
NodeRef play_node(NodeRef node) {
  bench_render(node);
  return node;
}

void *ylc_play_pattern_start(double quant, void *step, void *handle) {
  (void)quant;
  (void)step;
  (void)handle;
  schedules++;
  return NULL;
}

static void check_exit(void) {
  const char *workload = getenv("YLC_BENCH_WORKLOAD");
  assert(initializations == 1 && renders == 1);
  assert(schedules == (unsigned)(strcmp(workload, "fm_hmm") == 0));
}

__attribute__((constructor)) static void register_check(void) {
  assert(atexit(check_exit) == 0);
}
'''


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--rounds', type=int, default=5)
    parser.add_argument('--cpu', type=int)
    parser.add_argument('--output', type=Path)
    args = parser.parse_args()
    if args.rounds < 3:
        parser.error('--rounds must be at least 3')
    if args.cpu is not None:
        os.sched_setaffinity(0, {args.cpu})

    binary = ROOT / 'build/ylc'
    flags = ['-O3', '--base', str(ROOT)]
    samples = {}
    with tempfile.TemporaryDirectory(prefix='ylc-audio-bench-') as name:
        temporary = Path(name)
        helper = temporary / 'helper.c'
        helper.write_text(HELPER)
        library = temporary / 'helper.so'
        subprocess.run([
            'cc', '-shared', '-fPIC', '-I', str(ROOT), str(helper),
            '-L', str(ROOT / 'libs/engine/build'), '-lyalce_synth',
            f'-Wl,-rpath,{ROOT / "libs/engine/build"}', '-o', str(library)], check=True)
        imports = temporary / 'libraries.ylc'
        imports.write_text('''open libs/audio_jit/Timezone;
let bench_render = extern fn Ptr -> Int;
bench_render (Timezone.cosmic 8. 0.5 0.6 0.3 0. 0.);
();
''')
        workloads = {'libraries': imports, 'fm_hmm': ROOT / 'fm_hmm.ylc'}

        def run(workload, mode):
            cache = temporary / workload / mode
            if mode == 'cold':
                shutil.rmtree(cache, ignore_errors=True)
            env = dict(os.environ, LD_PRELOAD=str(library),
                       YLC_BENCH_WORKLOAD=workload, XDG_CACHE_HOME=str(cache))
            cache_flags = ['--no-cache'] if mode == 'source' else ['--debug-cache']
            start = time.perf_counter_ns()
            result = subprocess.run(
                [str(binary), *flags, *cache_flags, str(workloads[workload])],
                cwd=ROOT, env=env, input='', text=True, capture_output=True,
                timeout=TIMEOUT)
            elapsed = (time.perf_counter_ns() - start) / 1_000_000
            assert result.returncode == 0, result.stdout + result.stderr
            assert not result.stdout, result.stdout
            if mode == 'source':
                assert 'module-cache' not in result.stderr, result.stderr
                return elapsed
            status = 'miss' if mode == 'cold' else 'hit'
            for owner in OWNERS:
                pattern = rf'^module-cache {status} {re.escape(str(ROOT / owner))} (.+)$'
                match = re.search(pattern, result.stderr, re.MULTILINE)
                assert match, result.stderr
                counters = dict(field.split('=') for field in match[1].split())
                for stage in ('parse', 'infer', 'mir', 'native'):
                    assert int(counters[stage]) == int(mode == 'cold'), result.stderr
            return elapsed

        for workload in workloads:
            samples[workload] = {mode: [] for mode in MODES}
            # Prime a separate warm cache; every timed sample launches a process.
            cache = temporary / workload
            run(workload, 'source')
            run(workload, 'cold')
            shutil.copytree(cache / 'cold', cache / 'warm')
            run(workload, 'warm')
            for round_index in range(args.rounds):
                shift = round_index % len(MODES)
                for mode in MODES[shift:] + MODES[:shift]:
                    samples[workload][mode].append(run(workload, mode))
                print(f'{workload}: {round_index + 1}/{args.rounds}', flush=True)

    summary = {
        workload: {mode: {'median_ms': statistics.median(values),
                          'min_ms': min(values), 'max_ms': max(values)}
                   for mode, values in modes.items()}
        for workload, modes in samples.items()}
    report = dict(
        utc=datetime.now(timezone.utc).isoformat(), platform=platform.platform(),
        affinity=sorted(os.sched_getaffinity(0)), rounds=args.rounds, flags=flags,
        binary_sha256=digest(binary), source_sha256={
            path: digest(ROOT / path) for path in (*OWNERS, 'fm_hmm.ylc')},
        method='Fresh-process wall time through exit; 32 silent stereo frames. '
               'Device initialization and playback/scheduling are interposed. '
               'No-cache and every warm/cold owner stage count verified.',
        samples_ms=samples, summary=summary)
    rendered = json.dumps(report, indent=2) + '\n'
    if args.output:
        args.output.write_text(rendered)
    print(rendered, end='')


if __name__ == '__main__':
    main()
