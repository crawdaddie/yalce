"""Render Temper headlessly; compare its core and resampler independently."""
from array import array
import math
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
FRAMES = 8192
FACTOR = 8
TAPS = 257
DEFAULT = (20000., 1., 4., 1., 1., -60., -3.)
ALTERNATE = (1700., 6., -7., 3., 0.3, -24., -6.)
HELPER = r'''
#include "libs/engine/engine_core.h"
#include "lang/runtime/ylc_stdlib.h"
#include <assert.h>
#include <stdio.h>

void temper_init(int rate) {
  init_ctx();
  get_audio_ctx()->sample_rate = rate;
  get_audio_ctx()->spf = 1. / rate;
}

void temper_render(NodeRef node, _String path, int frames) {
  assert(node);
  NodeRef buffer = render_to_buf(frames, node);
  assert(buffer);
  FILE *file = fopen(path.chars + path.offset, "wb");
  assert(file);
  size_t count = (size_t)frames * buffer->output.layout;
  assert(fwrite(buffer->output.buf, sizeof(double), count, file) == count);
  assert(fclose(file) == 0);
}
'''


def coefficients():
    result = []
    for tap in range(TAPS):
        offset = tap - (TAPS - 1) / 2
        cutoff = 0.45 / FACTOR
        sinc = (math.sin(2 * math.pi * cutoff * offset) / (math.pi * offset)
                if offset else 2 * cutoff)
        angle = 2 * math.pi * tap / (TAPS - 1)
        result.append(sinc * (0.42 - 0.5 * math.cos(angle)
                              + 0.08 * math.cos(2 * angle)))
    total = sum(result)
    return [x / total for x in result]


class Reference:
    """Faust recurrence, using its rational transfer and peak follower."""
    def __init__(self, rate, parameters):
        self.rate = rate
        self.parameters = parameters
        self.controls = [0.] * 7
        self.w = [0.] * 2
        self.envelope = self.feedback = self.previous = self.allpass = 0.

    def tick(self, sample):
        cutoff, q, drive, curve, saturation, feedback, level = self.parameters
        targets = (saturation, 10 ** (feedback / 20),
                   1 / math.tan(math.pi * cutoff / self.rate), q, drive,
                   curve, 10 ** (level / 20))
        self.controls = [0.005 * x + 0.995 * old
                         for x, old in zip(targets, self.controls)]
        saturation, feedback, c, q, drive, curve, level = self.controls
        divisor = 1 + c * (c + 1 / q)
        w = sample - (2 * (1 - c * c) * self.w[0]
                      + (1 + c * (c - 1 / q)) * self.w[1]) / divisor
        x = (w + 2 * self.w[0] + self.w[1]) / divisor + feedback * self.feedback
        self.w = [w, self.w[0]]
        release = math.exp(-25 / self.rate)
        self.envelope = max(abs(x), (1 - release) * abs(x) + release * self.envelope)
        driven = max(-3., min(3., drive * x + self.envelope))
        # Written separately from the port's algebraically cancelled ratio.
        def soft(value):
            return value * (27 + value * value) / (27 + 9 * value * value)
        modulation = 0.24 * soft(curve * driven) / soft(curve)
        mixed = (1 - saturation) * x + saturation * modulation
        allpass = modulation * mixed + self.previous - modulation * self.allpass
        self.feedback = allpass + 0.995 * self.feedback - self.allpass
        self.previous, self.allpass = mixed, allpass
        return 4 * level * self.feedback


def oversampled(rate, parameters):
    """Zero stuffing, full-rate convolution, DSP, convolution, decimation."""
    fir = coefficients()
    reference = Reference(rate * FACTOR, parameters)
    wet = []
    for i in range(FRAMES * FACTOR):
        # The input is a unit impulse at host sample zero.
        wet.append(reference.tick(FACTOR * fir[i] if i < TAPS else 0.))
        if i % FACTOR == FACTOR - 1:
            yield sum(tap * wet[i - j] for j, tap in enumerate(fir) if j <= i)


def close(actual, expected, label):
    error = max(abs(a - b) for a, b in zip(actual, expected, strict=True))
    assert error < 1e-10, (label, error)


def args(parameters):
    return ' '.join(f'({x})' for x in parameters)


with tempfile.TemporaryDirectory(prefix='ylc-temper-') as directory:
    temp = Path(directory)
    (temp / 'helper.c').write_text(HELPER)
    library = temp / 'helper.so'
    subprocess.run([
        'cc', '-shared', '-fPIC', '-I', str(ROOT), str(temp / 'helper.c'),
        '-L', str(ROOT / 'libs/engine/build'), '-lyalce_synth',
        f'-Wl,-rpath,{ROOT / "libs/engine/build"}', '-o', str(library),
    ], check=True)
    module = (ROOT / 'libs/audio_jit/Temper.ylc').read_text()
    (temp / 'Temper.ylc').write_text(module.replace(
        'open DSP;', 'open test/fixtures/audio_jit/DSP_noinit;'))
    cases = {
        'default': 'Temper.default (trig 0.)',
        'explicit': f'Temper.process {args(DEFAULT)} (trig 0.)',
        'alternate': f'Temper.process {args(ALTERNATE)} (trig 0.)',
        'silent': 'Temper.default 0.',
        'stereo': 'Temper.default (~[trig 0., 0.])',
        'stereo_controls': f'Temper.process (~[20000., 1700.]) 1. 4. 1. 1. -60. -3. (trig 0.)',
        'right_control': 'Temper.process 1700. 1. 4. 1. 1. -60. -3. (trig 0.)',
        'dry': 'Temper.process 20000. 1. 4. 1. 0. -60. -3. (trig 0.)',
        'limits': 'Temper.process 20000. 8. -10. 4. 0. -24. 24. (trig 0.)',
        'clamped': 'Temper.process 1000000. 99. -99. 99. -1. 0. 99. (trig 0.)',
        'moving': '''Temper.process (sin_osc 7. |> scale_bp 100. 20000.)
          8. (sin_osc 3. |> scale_bp -10. 10.) 4. 0.5 -24. -3.
          (sin_osc 440. * 0.2)''',
        'stress': '''Temper.process 100. 8. 10. 4. 0. -24. 24.
          (sin_osc 733. * 4.)''',
        'demo': 'demo ()',
        'core': f'''let controls = [|0., 0., 0., 0., 0., 0., 0.|];
          let filter = [|0., 0.|];
          let history = [|0., 0., 0., 0.|];
          Temper.tick controls filter history spf 1700. 6. -7. 3. 0.3
            (Math.pow 10. (-24. / 20.)) (Math.pow 10. (-6. / 20.)) (trig 0.)''',
        'roundtrip': '''dsp_iter.int_fold (fn phase acc ->
          acc + fir8 (Double (7 - phase)) (fir8 (Double phase) (trig 0.)) / 8.
        ) 8 0.''',
    }
    for phase in range(FACTOR):
        cases[f'phase{phase}'] = f'fir8 {phase}. (trig 0.)'
    source = f'''open test/fixtures/audio_jit/DSP_noinit;
open Temper;
let _ = dlopen "{library}";
let temper_init = extern fn Int -> ();
let temper_render = extern fn Ptr -> String -> Int -> ();
'''
    source += (ROOT / 'temper_demo.ylc').read_text().replace(
        'open libs/audio_jit/Temper;', '').replace('demo () |> play_node;', '')
    for name, body in cases.items():
        source += f'let probe_{name} = @Audio fn () -> {body};;\n'
    for rate in (44100, 48000, 96000):
        source += f'temper_init {rate};\n'
        for name in cases:
            source += f'temper_render (probe_{name} ()) "{temp / (name + str(rate))}" {FRAMES};\n'
    path = temp / 'test.ylc'
    path.write_text(source)
    result = subprocess.run([
        ROOT / 'build/ylc', '--verify-ir', '--base', ROOT, path,
    ], cwd=ROOT, text=True, capture_output=True, timeout=120)
    assert result.returncode == 0, result.stdout + result.stderr
    fir = coefficients()
    for rate in (44100, 48000, 96000):
        rendered = {}
        for name in cases:
            samples = array('d')
            samples.frombytes((temp / (name + str(rate))).read_bytes())
            stereo = name in ('stereo', 'stereo_controls', 'demo')
            assert len(samples) == FRAMES * (2 if stereo else 1), name
            assert all(math.isfinite(x) for x in samples), (name, rate)
            rendered[name] = samples
        close(rendered['default'], rendered['explicit'], 'defaults')
        close(rendered['default'], oversampled(rate, DEFAULT), ('default', rate))
        close(rendered['alternate'], oversampled(rate, ALTERNATE), ('alternate', rate))
        reference = Reference(rate, ALTERNATE)
        close(rendered['core'], (reference.tick(float(i == 0)) for i in range(FRAMES)), 'core')
        assert not any(rendered['silent'])
        close(rendered['stereo'][::2], rendered['default'], 'stereo left')
        assert not any(rendered['stereo'][1::2]), 'stereo state leaked'
        close(rendered['stereo_controls'][::2], rendered['default'], 'left controls')
        close(rendered['stereo_controls'][1::2], rendered['right_control'], 'right controls')
        assert 0.001 < max(map(abs, rendered['demo'])) < 1.
        assert rendered['dry'] != rendered['default']
        assert rendered['moving'] != rendered['silent']
        close(rendered['clamped'], rendered['limits'], 'clamps')
        for phase in range(FACTOR):
            expected = [FACTOR * x for x in fir[phase::FACTOR]]
            expected += [0.] * (FRAMES - len(expected))
            close(rendered[f'phase{phase}'], expected, ('FIR phase', phase))
        expected = [sum(fir[j] * fir[i - j] for j in range(TAPS)
                        if 0 <= i - j < TAPS) * FACTOR
                    for i in range(FACTOR - 1, 2 * TAPS - 1, FACTOR)]
        expected += [0.] * (FRAMES - len(expected))
        close(rendered['roundtrip'], expected, 'FIR roundtrip')
    print('Temper core, 8x resampling, controls, stereo, and sample rates passed')
