"""Compare FDN renders with the original dense matrices, without audio hardware."""
from array import array
import math
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
RATES = (44100, 48000, 96000)
SECONDS = 3
DELAYS = {
    4: (0.0199, 0.0291, 0.0440, 0.0653),
    8: (0.0150, 0.0189, 0.0240, 0.0307, 0.0388, 0.0491, 0.0625, 0.0792),
}
HELPER = r'''
#include "libs/engine/engine_core.h"
#include "lang/runtime/ylc_stdlib.h"
#include <assert.h>
#include <stdio.h>
#include <time.h>

int fdn_test_init(int rate) {
  init_ctx();
  get_audio_ctx()->sample_rate = rate;
  get_audio_ctx()->spf = 1. / rate;
  return 0;
}

double fdn_test_render(NodeRef node, _String path, int seconds) {
  struct timespec start, end;
  assert(clock_gettime(CLOCK_MONOTONIC, &start) == 0);
  NodeRef buffer = render_to_buf(ctx_sample_rate() * seconds, node);
  assert(clock_gettime(CLOCK_MONOTONIC, &end) == 0);
  assert(buffer && buffer->output.layout == 1);
  FILE *file = fopen(path.chars + path.offset, "wb");
  assert(file);
  size_t count = (size_t)ctx_sample_rate() * seconds;
  assert(fwrite(buffer->output.buf, sizeof(double), count, file) == count);
  assert(fclose(file) == 0);
  const double nanoseconds = 1e9;
  return end.tv_sec - start.tv_sec + (end.tv_nsec - start.tv_nsec) / nanoseconds;
}
'''


def reference(size):
    params = ' '.join(f'd{i}' for i in range(size))
    matrix = ', '.join(str(2. / size - (row == col))
                       for row in range(size) for col in range(size))
    lines = ', '.join(f'(delay_line 1., d{i})' for i in range(size))
    filters = '|> Filter.lpf1p 15000. |> Filter.hpf1p 200.' if size == 8 else ''
    return f'''
let dense{size} = @Audio fn {params} rt60 inp ->
  let matrix = [| {matrix}, |];
  let weights = array_fill_const {size} {1. / size};
  let dls = [| {lines}, |];
  let first, _ = dls[0];
  let counter = [|0|];
  let w = counter[0];
  let y = dsp_iter.array_map (fn (dl, dt) -> tabread_samp dl (w - dt / spf)) dls;
  let mixed = array_fill_const {size} 0.
    |> Reverb.matrix_vec_mul_double {size} {size} matrix y;
  dsp_iter.array_mapi (fn i (dl, dt) ->
    dl[w] := inp + (mixed[i] * Math.pow 10. ((-3. * dt) / rt60) {filters})
  ) dls;
  counter[0] := (w + 1) % array_size first;
  inp + Reverb.vec_dot_double weights y
;;
'''


with tempfile.TemporaryDirectory(prefix='ylc-fdn-') as tmp:
    tmp = Path(tmp)
    (tmp / 'helper.c').write_text(HELPER)
    library = tmp / 'helper.so'
    subprocess.run([
        'cc', '-shared', '-fPIC', '-I', str(ROOT), str(tmp / 'helper.c'),
        '-L', str(ROOT / 'libs/engine/build'), '-lyalce_synth',
        f'-Wl,-rpath,{ROOT / "libs/engine/build"}', '-o', str(library),
    ], check=True)
    source = f'''open test/fixtures/audio_jit/DSP_noinit;
let _ = dlopen "{library}";
let fdn_test_init = extern fn Int -> Int;
let fdn_test_render = extern fn Ptr -> String -> Int -> Double;
'''
    cases = []
    for size, delays in DELAYS.items():
        source += reference(size)
        for mode in ('impulse', 'modulated', 'silence'):
            args = ' '.join(f'({delay} + motion)' for delay in delays)
            motion = 'sin_osc 0.7 * 0.0002' if mode == 'modulated' else '0.'
            decay = '(0.6 + sin_osc 0.3 * 0.1)' if mode == 'modulated' else '0.6'
            signal = '0.' if mode == 'silence' else '(trig 0. + sin_osc 173. * 0.07)'
            for kind, function in (('dense', f'dense{size}'), ('current', f'Reverb.fdn{size}')):
                name = f'{size}_{mode}_{kind}'
                source += f'''let probe_{name} = @Audio fn () ->
                  let motion = {motion};
                  {function} {args} {decay} {signal}
                ;;\n'''
                for rate in RATES:
                    key = f'{name}_{rate}'
                    source += f'fdn_test_init {rate};\n'
                    source += f'print `time_{key}={{fdn_test_render (probe_{name} ()) "{tmp / key}" {SECONDS}}}\\n`;\n'
                    cases.append((size, mode, kind, rate, key))
    path = tmp / 'test.ylc'
    path.write_text(source)
    result = subprocess.run([
        ROOT / 'build/ylc', '--verify-ir', '--base', ROOT, path,
    ], cwd=ROOT, text=True, capture_output=True, timeout=120)
    assert result.returncode == 0, result.stdout + result.stderr
    assert 'audio_jit:' not in result.stderr, result.stderr
    times = dict(line.split('=', 1) for line in result.stdout.splitlines()
                 if line.startswith('time_'))
    renders = {}
    for size, mode, kind, rate, key in cases:
        samples = array('d')
        samples.frombytes((tmp / key).read_bytes())
        assert len(samples) == rate * SECONDS, key
        assert all(math.isfinite(x) for x in samples), key
        if mode == 'silence':
            assert all(x == 0. for x in samples), key
        else:
            assert math.fsum(x * x for x in samples[rate:]) > 1e-8, key
        renders[size, mode, kind, rate] = samples

    max_error = 0.
    for size, mode, kind, rate, key in cases:
        if kind != 'current':
            continue
        reference_samples = renders[size, mode, 'dense', rate]
        error = max(abs(a - b) for a, b in zip(renders[size, mode, kind, rate], reference_samples))
        assert error < 1e-10, (key, error)
        max_error = max(max_error, error)
    print(f'FDN4/8 dense-reference checks passed; max error {max_error:.3g}')
    for size in DELAYS:
        elapsed = {kind: sum(float(times[f'time_{size}_{mode}_{kind}_48000'])
                             for mode in ('impulse', 'modulated', 'silence'))
                   for kind in ('dense', 'current')}
        print(f'FDN{size} render speed relative to dense: {elapsed["dense"] / elapsed["current"]:.2f}x')
