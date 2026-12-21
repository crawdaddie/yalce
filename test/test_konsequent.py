"""Render the Konsequent VCOs and filters without an audio device."""
from array import array
import math
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
FRAMES = 8192
HELPER = r'''
#include "libs/engine/engine_core.h"
#include "lang/runtime/ylc_stdlib.h"
#include <assert.h>
#include <stdio.h>

int ks_test_init(int rate) {
  init_ctx();
  get_audio_ctx()->sample_rate = rate;
  get_audio_ctx()->spf = 1. / rate;
  return 0;
}

int ks_test_render(NodeRef node, _String path, int frames) {
  NodeRef buffer = render_to_buf(frames, node);
  assert(buffer);
  FILE *file = fopen(path.chars + path.offset, "wb");
  assert(file);
  size_t count = (size_t)frames * buffer->output.layout;
  assert(fwrite(buffer->output.buf, sizeof(double), count, file) == count);
  assert(fclose(file) == 0);
  return 0;
}
'''


def soft(x):
    x = max(-3., min(3., x))
    return x * (27. + x * x) / (27. + 9. * x * x)


def ladder_impulse(rate, slope):
    """Source ladder equations, with no mixer or MULTIDRIVE."""
    y, ty, previous = [0.] * 4, [0.] * 4, 0.
    g = 1. - math.exp(-2. * math.pi * 1200. / rate)
    resonance = 1.45 * 0.6
    for frame in range(FRAMES):
        excitation = 0.36 if frame == 0 else 0.
        feedback = 0.5 * (y[3] + previous)
        previous = y[3]
        stage = soft(excitation * (1. + 1.2 * resonance)
                     - 4. * resonance * (feedback - 0.22 * excitation))
        for i in range(4):
            y[i] += g * (stage - ty[i])
            ty[i] = stage = soft(y[i])
        yield y[slope] * (1. + 0.55 * resonance) * (0.85 if slope == 0 else 1.)


with tempfile.TemporaryDirectory(prefix='ylc-konsequent-') as tmp:
    tmp = Path(tmp)
    (tmp / 'helper.c').write_text(HELPER)
    library = tmp / 'helper.so'
    subprocess.run([
        'cc', '-shared', '-fPIC', '-I', str(ROOT), str(tmp / 'helper.c'),
        '-L', str(ROOT / 'libs/engine/build'), '-lyalce_synth',
        f'-Wl,-rpath,{ROOT / "libs/engine/build"}', '-o', str(library),
    ], check=True)
    module = (ROOT / 'libs/audio_jit/Konsequent.ylc').read_text()
    (tmp / 'Konsequent.ylc').write_text(module.replace(
        'open DSP;', 'open test/fixtures/audio_jit/DSP_noinit;'))
    cases = {
        'tri': 'Konsequent.osc 440. Konsequent.triangle',
        'saw': 'Konsequent.osc 440. Konsequent.saw',
        'square': 'Konsequent.osc 440. Konsequent.square',
        'pulse': 'Konsequent.osc 440. Konsequent.pulse',
        'sub': 'Konsequent.sub 440.',
        'sync': 'Konsequent.sync_osc 440. 733. 0.4',
        'free': 'Konsequent.osc 733. 0.4',
        'drift': 'Konsequent.osc (Konsequent.drift 440. 1.) 0.4',
        'low_wave': 'Konsequent.osc 440. -1.',
        'high_wave': 'Konsequent.osc 440. 2.',
        'zero': 'Konsequent.osc 0. Konsequent.square',
        'stereo': 'Konsequent.osc (~[440., 733.]) Konsequent.saw',
        'stress': 'Konsequent.osc 1000000. 1. |> Konsequent.filter 1000000. 1. 1. Konsequent.db24',
        'silence': 'Konsequent.filter 1200. 1. 1. Konsequent.db24 0.',
        'drive': 'Konsequent.osc 440. 0.4 |> Konsequent.filter 1200. 0.6 0.8 Konsequent.db24',
        'drive_off': 'Konsequent.osc 440. 0.4 |> Konsequent.filter 1200. 0.6 0. Konsequent.db24',
        'filter_base': 'Konsequent.osc 440. 0.4 |> Konsequent.lowpass 1200. 0.6 Konsequent.db24',
        'moving': '''let wave = sin_osc 7. |> scale_bp 0. 1.;
          Konsequent.osc 440. wave |> Konsequent.filter
            (sin_osc 3. |> scale_bp 40. 18000.) 0.9 wave Konsequent.db18''',
        'demo': 'demo ()',
    }
    for slope in range(4):
        cases[f'ladder{slope}'] = f'Konsequent.lowpass 1200. 0.6 {slope}. (trig 0.)'
    source = f'''open test/fixtures/audio_jit/DSP_noinit;
open Konsequent;
let _ = dlopen "{library}";
let ks_test_init = extern fn Int -> Int;
let ks_test_render = extern fn Ptr -> String -> Int -> Int;
'''
    source += (ROOT / 'konsequent_demo.ylc').read_text().replace(
        'open libs/audio_jit/DSP;', 'open test/fixtures/audio_jit/DSP_noinit;').replace(
        'open libs/audio_jit/Konsequent;', 'open Konsequent;').replace(
        'demo () |> play_node;', '')
    for name, body in cases.items():
        source += f'let probe_{name} = @Audio fn () -> {body};;\n'
    for rate in (44100, 48000, 96000):
        source += f'ks_test_init {rate};\n'
        for name in cases:
            frames = rate * 4 if name == 'demo' else FRAMES
            source += f'ks_test_render (probe_{name} ()) "{tmp / (name + str(rate))}" {frames};\n'
    path = tmp / 'test.ylc'
    path.write_text(source)
    result = subprocess.run([
        ROOT / 'build/ylc', '--verify-ir', '--base', ROOT, path,
    ], cwd=ROOT, text=True, capture_output=True, timeout=120)
    assert result.returncode == 0, result.stdout + result.stderr
    for rate in (44100, 48000, 96000):
        rendered = {}
        for name in cases:
            samples = array('d')
            samples.frombytes((tmp / (name + str(rate))).read_bytes())
            frames = rate * 4 if name == 'demo' else FRAMES
            assert len(samples) == frames * (2 if name in ('stereo', 'demo') else 1), name
            assert all(math.isfinite(x) and abs(x) < 10. for x in samples), name
            rendered[name] = samples
        for name in ('tri', 'saw', 'square', 'pulse', 'sub'):
            samples = rendered[name]
            # Narrow pulses ring across zero; measure their fundamental instead.
            start = FRAMES // 4
            target = 220. if name == 'sub' else 440.
            def power(hz):
                real = sum(x * math.cos(2. * math.pi * hz * i / rate)
                           for i, x in enumerate(samples[start:]))
                imag = sum(x * math.sin(2. * math.pi * hz * i / rate)
                           for i, x in enumerate(samples[start:]))
                return real * real + imag * imag
            assert power(target) > 10. * max(power(target * 0.9), power(target * 1.1)), (name, rate)
        # Source 2x decimator's first output: even branch sees sub sample 1.
        even_gain = math.prod((0.035572986325, 0.268223042129, 0.554392021337,
                               0.772192382352, 0.915586680728))
        assert abs(rendered['sub'][0] - 0.5 * even_gain) < 1e-12
        odd_gain = math.prod((0.132792135946, 0.415490782908, 0.674172987728,
                              0.850958174092, 0.972370292771))
        step = 440. / (rate * 2.)
        edge = 1. - math.exp(-2. * math.pi * 15000. / (rate * 2.))
        first = (-1. + 4. * step / 3.) * edge
        second = first + (-1. + 4. * step - first) * edge
        assert abs(rendered['tri'][0] - 0.5 * (second * even_gain + first * odd_gain)) < 1e-12
        assert rendered['low_wave'] == rendered['tri']
        assert rendered['high_wave'] == rendered['pulse']
        assert max(map(abs, rendered['silence'])) == 0.
        assert max(map(abs, rendered['zero'])) < 2.
        assert rendered['sync'] != rendered['free']
        assert rendered['drive'] != rendered['drive_off']
        assert rendered['drive_off'] == rendered['filter_base']
        drive = 0.8
        gain = 1. + drive * drive * 12.
        blend = (drive - 0.45) / 0.55
        for dry, driven in zip(rendered['filter_base'], rendered['drive']):
            ota = soft(dry * gain + 0.2 * drive) - soft(0.2 * drive)
            y = ota * (1. + blend * 6.)
            hard = y / (1. + y ** 4) ** 0.25
            expected = (ota + (hard - ota) * blend) * (0.6 / soft(0.6 * gain)) ** 1.4
            assert abs(driven - expected) < 1e-10
        assert 0.01 < max(map(abs, rendered['demo'])) < 1.
        assert rendered['demo'][::2] != rendered['demo'][1::2]
        assert rendered['stereo'][::2] == rendered['saw']
        assert rendered['stereo'][::2] != rendered['stereo'][1::2]
        for slope in range(4):
            error = max(abs(a - b) for a, b in zip(rendered[f'ladder{slope}'], ladder_impulse(rate, slope)))
            assert error < 1e-10, (rate, slope, error, list(rendered[f'ladder{slope}'][:8]), list(ladder_impulse(rate, slope))[:8])
    print('Konsequent pitch, sync, stereo, controls, ladder reference and stability passed')
