"""Render TIMEZONE ports without an audio device."""
from array import array
import math
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
RATE = 48000
SECONDS = 6
CHANNELS = 2
REVERBS = ('plate_tank', 'hall', 'cosmic', 'cosmic2', 'cosmic_moving')
STEREO_REVERBS = ('cosmic2', 'cosmic_moving')
HELPER = r'''
#include "libs/engine/engine_core.h"
#include "lang/runtime/ylc_stdlib.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>

int tz_test_init(int rate) {
  init_ctx();
  Ctx *context = get_audio_ctx();
  context->sample_rate = rate;
  context->spf = 1. / rate;
  srand(1);
  return 0;
}

int tz_test_render(NodeRef node, _String path, int seconds) {
  NodeRef buffer = render_to_buf(ctx_sample_rate() * seconds, node);
  assert(buffer && buffer->output.layout == 2);
  FILE *file = fopen(path.chars + path.offset, "wb");
  assert(file);
  size_t count = (size_t)ctx_sample_rate() * seconds * buffer->output.layout;
  assert(fwrite(buffer->output.buf, sizeof(double), count, file) == count);
  assert(fclose(file) == 0);
  return 0;
}
'''


def energy(samples, start, end, rate=RATE):
    return math.fsum(x * x for x in samples[int(start * rate) * CHANNELS:
                                          int(end * rate) * CHANNELS])


with tempfile.TemporaryDirectory(prefix='ylc-timezone-') as tmp:
    tmp = Path(tmp)
    (tmp / 'helper.c').write_text(HELPER)
    library = tmp / 'helper.so'
    subprocess.run([
        'cc', '-shared', '-fPIC', '-I', str(ROOT), str(tmp / 'helper.c'),
        '-L', str(ROOT / 'libs/engine/build'), '-lyalce_synth',
        f'-Wl,-rpath,{ROOT / "libs/engine/build"}', '-o', str(library),
    ], check=True)
    (tmp / 'Timezone.ylc').write_text((ROOT / 'libs/audio_jit/Timezone.ylc').read_text().replace(
        'open DSP;', 'open test/fixtures/audio_jit/DSP_noinit;'))
    source = 'open test/fixtures/audio_jit/DSP_noinit;\nopen Timezone;\n'
    source += f'\nlet _ = dlopen "{library}";\n'
    source += 'let tz_test_init = extern fn Int -> Int;\n'
    source += 'let tz_test_render = extern fn Ptr -> String -> Int -> Int;\n'
    source += '''let level_drums = @Audio fn () ->
      (white () * decay 0.02 (trig 8.)
        + sin_osc 80. * decay 0.1 (trig 1.6666666666666667))
        |> Filter.hpf 150. 0.707
    ;;\n'''
    source += '''let moving_default = @Audio fn rt low high movement freeze input ->
      Timezone.cosmic_moving rt low high movement 1. 1. 1. 1. freeze input
    ;;\n'''
    cases = {}
    for name in STEREO_REVERBS:
        prefix = 'moving_default' if name == 'cosmic_moving' else f'Timezone.{name}'
        for onset in (0, RATE):
            cases[f'{name}_onset_{onset}'] = f'''let frame = [|0|];
              let impulse = if frame[0] == {onset} then 1. else 0.;
              frame[0] := frame[0] + 1;
              {prefix} 2. 0.5 0.6 0. 0. impulse'''
    for name in REVERBS:
        prefix = 'moving_default' if name == 'cosmic_moving' else f'Timezone.{name}'
        cases[name] = f'{prefix} 1. 0.5 0.6 0.3 0. (trig 0.)'
        cases[name + '_silence'] = f'{prefix} 60. 1. 1. 1. 1. 0.'
        cases[name + '_long'] = f'{prefix} 5. 0.5 0.6 0.3 0. (trig 0.)'
        cases[name + '_frozen'] = f'''let age = sweep 1. (trig 0.);
          let hold = if age >= 1. then 1. else 0.;
          {prefix} 2. 0.5 0.6 0. hold (trig 0.)'''
        cases[name + '_blocked'] = f'''let age = sweep 1. (trig 0.);
          let hold = if age >= 1. then 1. else 0.;
          let extra = if age >= 2. && age < 2.01 then 10. else 0.;
          {prefix} 2. 0.5 0.6 0. hold (trig 0. + extra)'''
    cases.update({
        'dry_level': '''let source = sin_osc 500. * decay 0.1 (trig 1.);
          ~[source, source]''',
        'cosmic_level': '''sin_osc 500. * decay 0.1 (trig 1.)
          |> Timezone.cosmic 4. 0.5 0.65 0.3 0.''',
        'cosmic2_level': '''sin_osc 500. * decay 0.1 (trig 1.)
          |> Timezone.cosmic2 4. 0.5 0.65 0.3 0.''',
        'morph_cosmic_level': '''sin_osc 500. * decay 0.1 (trig 1.)
          |> Timezone.morph 1. 4. 0.5 0.65 0.3 0.''',
        'hall_drums_level': 'level_drums () |> Timezone.hall 4. 0.5 0.65 0.3 0.',
        'cosmic_drums_level': 'level_drums () |> Timezone.cosmic 4. 0.5 0.65 0.3 0.',
        'cosmic2_drums_level': 'level_drums () |> Timezone.cosmic2 4. 0.5 0.65 0.3 0.',
        'morph_cosmic_drums_level': 'level_drums () |> Timezone.morph 1. 4. 0.5 0.65 0.3 0.',
        'morph': 'Timezone.morph (sin_osc 0.2 |> scale_bp 0. 1.) 3. 0.5 0.6 0.3 0. (trig 0.)',
        'reverse': 'Timezone.reverse_tail 0.2 1. (sweep 1. (trig 0.)) |> pan 2 0.5',
        'reverse_off': 'Timezone.reverse_tail 1. 0. 0.25 |> pan 2 0.5',
        'glitch': 'Timezone.glitch_tail 1. 1. 0.25 |> pan 2 0.5',
        'glitch_off': 'Timezone.glitch_tail 0. 1. 0.25 |> pan 2 0.5',
        'gated': '''let trigger = trig 0.;
          let dry = sin_osc 500. * rect 0.1 trigger;
          Timezone.hall 3. 0.5 0.6 0.3 0. dry
            |> Timezone.gate_tail 0.5 0. dry''',
        'shimmer': 'Timezone.shimmer 3. 0.5 0.6 0.3 1. 0. (trig 0.)',
        'shimmer_silence': 'Timezone.shimmer 60. 1. 1. 1. 1. 1. 0.',
        'shimmer_off': 'Timezone.shimmer 3. 0.5 0.6 0.3 0. 0. (trig 0.)',
        'shimmer_tone': 'Timezone.shimmer 3. 0.5 0.6 0.3 1. 0. (sin_osc 500. * 0.05)',
        'shimmer_tone_off': 'Timezone.shimmer 3. 0.5 0.6 0.3 0. 0. (sin_osc 500. * 0.05)',
        'stress': 'Timezone.morph 0.75 60. 1. 1. 1. 0. (sin_osc 110. * 0.1)',
        'moving_stress': 'Timezone.cosmic_moving 60. 1. 1. 1. 1000. 100. 8. 100. 0. (sin_osc 110. * 0.1)',
        'moving_controls_live': '''let speed = sin_osc 2. |> scale_bp 0. 100.;
          Timezone.cosmic_moving 5. 0.5 0.6 1. 16. speed 4. speed 0. (sin_osc 110. * 0.1)''',
        'moving_fixed_matrix': 'Timezone.cosmic_moving 1. 0.5 0.6 0.3 1. 1. 0. 1. 0. (trig 0.)',
        'moving_all_off': 'Timezone.cosmic_moving 2. 0.5 0.6 0. 0. 0. 0. 0. 0. (trig 0.)',
        'moving_negative': 'Timezone.cosmic_moving 2. 0.5 0.6 0. -1. -1. -1. -1. 0. (trig 0.)',
    })
    # Each new multiplier must independently change the rendered tail.
    for index, value in enumerate((4., 8., 2., 10.)):
        controls = [1., 1., 1., 1.]
        controls[index] = value
        args = ' '.join(f'{control:.1f}' for control in controls)
        cases[f'moving_control_{index}'] = f'Timezone.cosmic_moving 1. 0.5 0.6 0.3 {args} 0. (trig 0.)'
    for name in STEREO_REVERBS:
        controls = '1. 1. 1. 1. ' if name == 'cosmic_moving' else ''
        for side, signal in (('equal', '~[pulse, pulse]'), ('left', '~[pulse, 0.]'), ('right', '~[0., pulse]')):
            cases[f'{name}_stereo_{side}'] = f'''let pulse = trig 0.;
              Timezone.{name}_stereo 1. 0.5 0.6 0.3 {controls}0. ({signal})'''
        cases[f'{name}_stereo_silence'] = f'Timezone.{name}_stereo 60. 1. 1. 1. {controls}1. (~[0., 0.])'
    for name, body in cases.items():
        source += f'let probe_{name} = @Audio fn () -> {body};;\n'
        source += f'tz_test_init {RATE};\n'
        source += f'tz_test_render (probe_{name} ()) "{tmp / name}" {SECONDS};\n'
    for rate in (44100, 96000):
        for name in REVERBS + tuple(name + '_stereo_equal' for name in STEREO_REVERBS):
            source += f'tz_test_init {rate};\n'
            source += f'tz_test_render (probe_{name} ()) "{tmp / (name + str(rate))}" 2;\n'
    path = tmp / 'test.ylc'
    path.write_text(source)
    result = subprocess.run([
        ROOT / 'build/ylc', '--verify-ir', '--base', ROOT, path,
    ], cwd=ROOT, text=True, capture_output=True, timeout=240)
    assert result.returncode == 0, (result.returncode, result.stdout + result.stderr)
    assert 'delay_line size must be' not in result.stderr, result.stderr
    assert 'domain must be static' not in result.stderr, result.stderr
    renders = {}
    for name in cases:
        samples = array('d')
        samples.frombytes((tmp / name).read_bytes())
        assert len(samples) == RATE * SECONDS * CHANNELS, name
        assert all(math.isfinite(x) for x in samples), name
        assert max(map(abs, samples)) < 12., name
        renders[name] = samples

    # cosmic2 changes implementation only, including the original pair rotations.
    for suffix in ('', '_long', '_frozen', '_blocked', '_level', '_drums_level'):
        error = max(abs(a - b) for a, b in zip(renders['cosmic' + suffix], renders['cosmic2' + suffix]))
        assert error < 1e-10, ('cosmic2 differs from cosmic', suffix, error)

    for name in STEREO_REVERBS:
        error = max(abs(a - b) for a, b in zip(renders[name], renders[name + '_stereo_equal']))
        assert error < 1e-10, ('stereo dual-mono mismatch', name, error)
        difference = [a - b for a, b in zip(renders[name + '_stereo_left'], renders[name + '_stereo_right'])]
        assert energy(difference, 0., 6.) > energy(renders[name], 0., 6.) * 0.01, name
        assert all(x == 0. for x in renders[name + '_stereo_silence']), name
        for rate in (44100, 96000):
            mono = array('d')
            stereo = array('d')
            mono.frombytes((tmp / (name + str(rate))).read_bytes())
            stereo.frombytes((tmp / (name + '_stereo_equal' + str(rate))).read_bytes())
            assert len(stereo) == len(mono), (name, rate)
            assert max(abs(a - b) for a, b in zip(mono, stereo)) < 1e-10, (name, rate)

    # A send must remain audible: wet RMS within 20 dB of the dry signal.
    minimum_wet = energy(renders['dry_level'], 2., 6.) * 0.01
    for name in ('cosmic_level', 'cosmic2_level', 'morph_cosmic_level'):
        actual = energy(renders[name], 2., 6.)
        assert actual >= minimum_wet, (name, actual, minimum_wet)

    # Switching the demo from hall to cosmic must stay within 6 dB RMS.
    hall_drums = energy(renders['hall_drums_level'], 2., 6.)
    for name in ('cosmic_drums_level', 'cosmic2_drums_level', 'morph_cosmic_drums_level'):
        actual = energy(renders[name], 2., 6.)
        assert 0.25 <= actual / hall_drums <= 4., (name, actual, hall_drums)

    for name in REVERBS:
        samples = renders[name]
        assert energy(samples, 0., 1.) > 1e-8, name
        assert all(x == 0. for x in samples[:int(0.001 * RATE) * CHANNELS]), name
        assert energy(samples, 4., 6.) < energy(samples, 0., 2.) * 0.01, name
        assert energy(renders[name + '_long'], 3., 5.) > energy(samples, 3., 5.) * 10., name
        assert all(x == 0. for x in renders[name + '_silence']), name
        assert renders[name + '_frozen'] == renders[name + '_blocked'], name
        width = math.fsum((l - r) ** 2 for l, r in zip(samples[::2], samples[1::2]))
        assert width > 1e-8, name
        assert energy(renders[name + '_frozen'], 4., 6.) > 1e-8, name
        for rate in (44100, 96000):
            other = array('d')
            other.frombytes((tmp / (name + str(rate))).read_bytes())
            assert len(other) == rate * 2 * CHANNELS, (name, rate)
            assert all(math.isfinite(x) for x in other), (name, rate)
            assert energy(other, 0., 1., rate) > 1e-8, (name, rate)
            if name == 'cosmic2':
                original = array('d')
                original.frombytes((tmp / ('cosmic' + str(rate))).read_bytes())
                assert max(abs(a - b) for a, b in zip(original, other)) < 1e-10, rate

    # Matrix motion must change the tail, beyond numerical roundoff.
    difference = [a - b for a, b in zip(renders['cosmic_moving'], renders['cosmic2'])]
    assert energy(difference, 0., 6.) > energy(renders['cosmic2'], 0., 6.) * 0.01
    for index in range(4):
        difference = [a - b for a, b in zip(renders[f'moving_control_{index}'], renders['cosmic_moving'])]
        assert energy(difference, 0., 6.) > energy(renders['cosmic_moving'], 0., 6.) * 1e-4, index
    assert renders['moving_negative'] == renders['moving_all_off']

    # Both versions retain time-varying pair rotations when delay modulation is off.
    for name in STEREO_REVERBS:
        first = renders[f'{name}_onset_0'][:5 * RATE * CHANNELS]
        later = renders[f'{name}_onset_{RATE}'][RATE * CHANNELS:]
        difference = [a - b for a, b in zip(first, later)]
        assert energy(difference, 0., 5.) > energy(first, 0., 5.) * 1e-6, name

    assert energy(renders['shimmer_off'], 0., 1.) > 1e-8
    assert all(x == 0. for x in renders['shimmer_silence'])
    assert max(map(abs, renders['gated'][RATE * CHANNELS:])) < 1e-8
    assert renders['glitch'] != renders['glitch_off']
    for channel in range(CHANNELS):
        assert all(x == renders['glitch_off'][channel]
                   for x in renders['glitch_off'][channel::CHANNELS])
    assert renders['reverse_off'] == renders['glitch_off']

    # A ramp makes the reverse heads' positions analytically observable.
    samples = renders['reverse']
    window = 0.25
    pan_gain = math.sqrt(0.5)
    for frame in range(RATE, 2 * RATE, 997):
        phase = ((frame + 1) / (RATE * window)) % 1.
        expected = 0.
        for offset in (0., 0.5):
            p = (phase + offset) % 1.
            distance = 2. + 2. * p * window * RATE
            expected += ((frame + 1 - distance) / RATE) * math.sin(math.pi * p) ** 2
        assert abs(samples[frame * CHANNELS] - expected * 1.1 * pan_gain) < 1e-7

    def tone_power(samples, frequency):
        signal = samples[3 * RATE * CHANNELS::CHANNELS]
        phase = 2. * math.pi * frequency / RATE
        real = math.fsum(x * math.cos(phase * i) for i, x in enumerate(signal))
        imag = math.fsum(x * math.sin(phase * i) for i, x in enumerate(signal))
        return real * real + imag * imag

    octave = tone_power(renders['shimmer_tone'], 1000.)
    assert octave > tone_power(renders['shimmer_tone_off'], 1000.) * 10.
    print('TIMEZONE decay, stereo, freeze, reverse, glitch, gate, shimmer, and rate checks passed')
