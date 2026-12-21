#!/usr/bin/env python3
"""Compare FM phase wrapping through generated audio-JIT frame adapters."""
import argparse
import os
from pathlib import Path
import re
import shlex
import statistics
import struct
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
LLVM_CONFIG = os.environ.get('LLVM_CONFIG', '/usr/lib/llvm21/bin/llvm-config')
ROUNDS = 7
SAMPLES = 2000000
CAPTURE_SAMPLES = 4096
SAMPLE_TOLERANCE = 1e-12
CASES = ('single', 'stack', 'feedback', 'negative', 'wide')
WRAPS = {
    'conditional': '''double next = state->phase + freq * spf;
  if (next >= 1.0) { next -= 1.0; }
  if (next < 0.0 || next >= 1.0) { next -= floor(next); }
  state->phase = next;''',
    'floor': '''double next = state->phase + freq * spf;
  state->phase = next - floor(next);''',
}


parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--tables', action='store_true', help='Compare sine, square and saw wrapping')
args = parser.parse_args()
if args.tables:
    CASES = ('sine', 'square', 'saw', 'sine4', 'square4', 'saw4', 'negative', 'wide')
    WRAPS = {
        'fmod': 'state->phase = fmod(state->phase + freq * spf, 1.0);',
        'floor': 'double next = state->phase + freq * spf;\n  state->phase = next - floor(next);',
    }
baseline, candidate = WRAPS


def run(args, cwd=ROOT):
    result = subprocess.run(args, cwd=cwd, text=True, capture_output=True, timeout=120)
    assert result.returncode == 0, result.stdout + result.stderr
    return result.stdout


with tempfile.TemporaryDirectory(prefix='ylc-fm-bench-') as directory:
    temp = Path(directory)
    helper = temp / 'bench.c'
    helper.write_text(r'''
#include "libs/engine/node.h"
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <time.h>

static const double sample_period = 1.0 / 48000.0;
static const int capture_samples = 4096;
static const int samples = 2000000;
static volatile double sink;

/* Time real generated frame adapters; graph allocation and JIT compilation are excluded. */
void bench(Node *node) {
  Node *inputs[MAX_INPUTS] = {0};
  assert(node && node->frame_perform && node->output.size > 0);
  for (int i = 0; i < node->num_inputs; i++) {
    inputs[i] = (Node *)node->connections[i].source_node_index;
  }
  FILE *capture = fopen("samples.bin", "ab");
  assert(capture);
  for (int i = 0; i < capture_samples; i++) {
    int frame = i % node->output.size;
    node->frame_perform(node, node->state_ptr, inputs, frame, sample_period);
    double value = node->output.buf[frame * node->output.layout];
    assert(isfinite(value));
    assert(fwrite(&value, sizeof(value), 1, capture) == 1);
  }
  fclose(capture);
  double sum = 0.0;
  clock_t start = clock();
  for (int i = 0; i < samples; i++) {
    int frame = i % node->output.size;
    node->frame_perform(node, node->state_ptr, inputs, frame, sample_period);
    sum += node->output.buf[frame * node->output.layout];
  }
  sink = sum;
  printf("BENCH %.9f\n", (double)(clock() - start) / CLOCKS_PER_SEC);
}
''')
    library = temp / 'bench.so'
    run(['cc', '-O3', '-shared', '-fPIC', '-I', str(ROOT), str(helper), '-o', str(library)])
    source = (ROOT / 'libs/audio_jit/osc_kernels.c').read_text()
    start = source.index('ylc_audio_fm_op_kernel(')
    finish = source.index('  return sample;', start)
    kernel = source[start:finish]
    flags = shlex.split(run([LLVM_CONFIG, '--cflags']))
    clang = str(Path(run([LLVM_CONFIG, '--bindir']).strip()) / 'clang')
    script = temp / 'bench.ylc'
    script_source = f'''
let _ = dlopen "{ROOT}/libs/audio_jit/libaudio_jit.so";
let _ = dlopen "{library}";
open libs/audio_jit/DSP_common;
let bench = extern fn Ptr -> ();
let single = @Audio fn freq -> fm_op freq (sin_osc 137. * 0.2);;
let stack = @Audio fn freq ->
  let d = fm_op (freq * 4.) 0.;
  let c = fm_op (freq * 3.) (d * 0.3);
  let b = fm_op (freq * 2.) (c * 0.3);
  fm_op freq (b * 0.3)
;;
let feedback = @Audio fn freq ->
  let previous = [| 0. |];
  let value = fm_op (freq * 2.) (previous[0] * 0.08);
  previous[0] := value;
  fm_op freq (value * 0.3)
;;
let wide = @Audio fn freq -> fm_op freq (sin_osc 137. * 4.);;
bench (single 440.);
bench (stack 110.);
bench (feedback 110.);
bench (stack -110.);
bench (wide 120000.);
'''
    if args.tables:
        script_source = script_source[:script_source.index('let single =')]
        for name, oscillator in (('sine', 'sin_osc'), ('square', 'sq_osc'), ('saw', 'saw_osc')):
            script_source += f'let {name} = @Audio fn freq -> {oscillator} freq;;\n'
            script_source += f'let {name}4 = @Audio fn freq ->\n'
            script_source += f'  {oscillator} freq + {oscillator} (freq * 1.01)\n'
            script_source += f'  + {oscillator} (freq * 2.) + {oscillator} (freq * 3.)\n;;\n'
        for name in CASES[:6]:
            script_source += f'bench ({name} 440.);\n'
        script_source += 'bench (sine -440.);\nbench (saw 120000.);\n'
    script.write_text(script_source)
    for name, replacement in WRAPS.items():
        work = temp / name
        bitcode = work / 'libs/audio_jit/build/osc_kernels.bc'
        bitcode.parent.mkdir(parents=True)
        updated = re.sub(r'double next = state->phase \+ freq \* spf;.*?state->phase = [^;]+;',
                         replacement, kernel, count=1, flags=re.S)
        variant = temp / f'{name}.c'
        variant_source = source[:start] + updated + source[finish:]
        if args.tables:
            variant_source = source
            for oscillator in ('sin', 'sq', 'saw'):
                first = variant_source.index(f'ylc_audio_{oscillator}_osc_kernel(')
                last = variant_source.index('  return sample;', first)
                body = variant_source[first:last]
                body, replacements = re.subn(
                    r'^  (?:state->phase = fmod\(state->phase \+ freq \* spf, 1\.0\);|double next = state->phase \+ freq \* spf;\n  state->phase = next - floor\(next\);)',
                    '  ' + replacement, body, count=1, flags=re.M)
                assert replacements == 1, oscillator
                variant_source = variant_source[:first] + body + variant_source[last:]
        variant.write_text(variant_source)
        run([clang, '-O3', '-fPIC', '-g0', '-emit-llvm', '-c', *flags,
             '-I', str(ROOT / 'lang'), '-I', str(ROOT / 'lang/backend_llvm'),
             '-I', str(ROOT / 'engine'), '-I', str(ROOT / 'libs/audio_jit'),
             str(variant), '-o', str(bitcode)])

    # Pin both variants to the same core and alternate order to reduce timing bias.
    cpu = min(os.sched_getaffinity(0))
    os.sched_setaffinity(0, {cpu})
    results = {name: [] for name in WRAPS}
    captures = {}
    for round_index in range(ROUNDS + 1):
        order = list(WRAPS) if round_index % 2 == 0 else list(reversed(WRAPS))
        for name in order:
            work = temp / name
            capture = work / 'samples.bin'
            if capture.exists():
                capture.unlink()
            output = run([str(ROOT / 'build/ylc'), '--base', str(ROOT), str(script)], cwd=work)
            timings = [float(value) for value in re.findall(r'^BENCH ([\d.]+)$', output, re.M)]
            assert len(timings) == len(CASES), output
            data = capture.read_bytes()
            assert len(data) == len(CASES) * CAPTURE_SAMPLES * 8
            captures[name] = struct.unpack(f'{len(data) // 8}d', data)
            if round_index > 0:
                results[name].append(timings)
    print(f'CPU {cpu}; {ROUNDS} measured rounds; {SAMPLES} frames/case')
    for index, case in enumerate(CASES):
        before = statistics.median(row[index] for row in results[baseline])
        after = statistics.median(row[index] for row in results[candidate])
        first = index * CAPTURE_SAMPLES
        last = first + CAPTURE_SAMPLES
        error = max(abs(a-b) for a, b in zip(captures[baseline][first:last],
                                            captures[candidate][first:last]))
        # Negative table phases intentionally change from extrapolation to periodic lookup.
        if not (args.tables and case == 'negative'):
            assert error <= SAMPLE_TOLERANCE, f'{case}: sample error {error}'
        print(f'{case}: {baseline}={before:.6f}s {candidate}={after:.6f}s '
              f'speedup={before/after:.3f}x max_sample_error={error:.3g}')
