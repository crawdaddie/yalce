#!/usr/bin/env python3
"""Render Synth Secrets and synth-recipes without opening an audio device."""
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
RECIPES = {
    'synth-secrets/foundations.ylc': ('subtractive_pluck', 'ring_chime', 'fm_tone'),
    'synth-secrets/acoustic.ylc': ('brass', 'pluck'),
    'synth-secrets/keys-effects.ylc': ('string_pad', 'tonewheel'),
    'synth-recipes/guitars.ylc': ('acoustic_guitar', 'electric_guitar'),
    'synth-recipes/advanced.ylc': ('additive_pluck', 'vowel_ee', 'sample_hold',
                                'body_pluck', 'spit_brass', 'pwm_pad'),
    'synth-recipes/percussion.ylc': ('timpani', 'bell', 'acoustic_piano'),
    'synth-recipes/organ.ylc': ('drawbar_organ',),
    'synth-recipes/winds.ylc': ('pan_pipe', 'flute', 'recorder', 'clarinet', 'violin'),
    'synth-recipes/effects.ylc': (),
    'synth-recipes/foundations.ylc': (),
    'synth-recipes/acoustic.ylc': (),
    'synth-recipes/keys-effects.ylc': (),
}
DEMO_COUNTS = {
    'foundations.ylc': 3, 'acoustic.ylc': 4, 'keys-effects.ylc': 2,
    'guitars.ylc': 2, 'advanced.ylc': 7, 'percussion.ylc': 7,
    'organ.ylc': 1, 'winds.ylc': 5, 'effects.ylc': 5,
}
EFFECTS = ('chorus', 'flanger', 'rotary', 'echo', 'short_room')
SAMPLE_RATES = (44100, 48000)
FREQUENCIES = (110, 440, 880)
DURATIONS = (0.005, 0.25, 1.0)
TAIL_SECONDS = 1.0


def run(args, cwd=ROOT):
    result = subprocess.run(args, cwd=cwd, capture_output=True, text=True, timeout=90)
    output = result.stdout + result.stderr
    assert result.returncode == 0, output
    return output


with tempfile.TemporaryDirectory(prefix='ylc-synth-secrets-') as directory:
    temp = Path(directory)
    # JIT kernels use a relative path; keep compiler artifacts outside the repo.
    (temp / 'libs').symlink_to(ROOT / 'libs', target_is_directory=True)
    helper = temp / 'probe.c'
    helper.write_text(r'''
#include "engine/node.h"
#include <assert.h>
#include <math.h>

static double last_sound_end = 0.0;

void check_voice(Node *node, double seconds, double rate, int channels) {
  assert(node && node->frame_perform && node->output.layout == channels);
  Node *inputs[MAX_INPUTS] = {0};
  for (int i = 0; i < node->num_inputs; i++) {
    inputs[i] = (Node *)node->connections[i].source_node_index;
  }

  const double silence = 0.000001;
  const double tail_window = 0.02;
  const int frames = (int)(seconds * rate);
  double energy = 0.0;
  double stereo = 0.0;
  last_sound_end = 0.0;
  for (int i = 0; i < frames; i++) {
    int frame = i % node->output.size;
    node->frame_perform(node, node->state_ptr, inputs, frame, 1.0 / rate);
    if (channels == 2) {
      stereo += fabs(node->output.buf[frame * 2] - node->output.buf[frame * 2 + 1]);
    }
    for (int lane = 0; lane < node->output.layout; lane++) {
      double sample = node->output.buf[frame * node->output.layout + lane];
      assert(isfinite(sample) && fabs(sample) < 1.0);
      energy += sample * sample;
      if (fabs(sample) > silence) {
        last_sound_end = (i + 1) / rate;
      }
      if (i / rate > seconds - tail_window) {
        assert(fabs(sample) < silence);
      }
    }
  }
  assert(energy > silence && node->trig_end);
  assert(channels == 1 || stereo > silence);
}

static int demo_count = 0;

Node *probe_play(Node *node) {
  const double demo_seconds = 8.0;
  const double sample_rate = 48000.0;
  check_voice(node, demo_seconds, sample_rate, node->output.layout);
  demo_count++;
  return node;
}

void check_count(int expected) {
  assert(demo_count == expected);
}

void check_pause(double seconds) {
  const double silent_gap = 1.0;
  assert(isfinite(seconds) && seconds >= last_sound_end + silent_gap);
}

enum Expectation { SILENT, AUDIBLE, TAIL };

void check_effect(Node *node, double rate, int channels, enum Expectation expected) {
  assert(node && node->frame_perform && node->output.layout == channels);
  Node *inputs[MAX_INPUTS] = {0};
  for (int i = 0; i < node->num_inputs; i++) {
    inputs[i] = (Node *)node->connections[i].source_node_index;
  }

  const double seconds = 0.6;
  const double silence = 0.000001;
  const double tail_start = 0.05;
  double energy = 0.0;
  double tail_energy = 0.0;
  for (int i = 0; i < (int)(seconds * rate); i++) {
    int frame = i % node->output.size;
    node->frame_perform(node, node->state_ptr, inputs, frame, 1.0 / rate);
    for (int lane = 0; lane < channels; lane++) {
      double sample = node->output.buf[frame * channels + lane];
      assert(isfinite(sample) && fabs(sample) < 1.0);
      energy += sample * sample;
      if (i / rate > tail_start) {
        tail_energy += sample * sample;
      }
      if (expected == SILENT) {
        assert(fabs(sample) < silence);
      }
    }
  }
  assert(expected == SILENT || energy > silence);
  assert(expected != TAIL || tail_energy > silence);
}
''')
    library = temp / 'probe.so'
    run(['cc', '-shared', '-fPIC', '-I', str(ROOT), str(helper), '-lm', '-o', str(library)])
    total_checks = 0
    for filename, voices in RECIPES.items():
        source = (ROOT / filename).read_text().replace(
            'open libs/audio_jit/DSP;',
            f'let _ = dlopen "{ROOT}/libs/audio_jit/libaudio_jit.so";\n'
            'open libs/audio_jit/DSP_common;\n'
            f'let _ = dlopen "{library}";\n'
            'let probe_play = extern fn Ptr -> Ptr;\n'
            'let play_node = fn node -> probe_play node;;', 1)
        checks = []
        if filename == 'synth-recipes/advanced.ylc':
            source += '''
let vocoder_probe = @Audio fn () ->
  vocoder (saw_osc 220. * 0.3) (saw_osc 110. * 0.3)
;;
let vocoder_silent = @Audio fn () -> vocoder (saw_osc 220.) 0.;;
'''
        if filename == 'synth-recipes/effects.ylc':
            for effect in EFFECTS:
                args = '0.8 ' if effect in ('chorus', 'flanger', 'rotary') else ''
                source += (f'\nlet {effect}_probe = @Audio fn () -> '
                           f'{effect} {args}(sin_osc 220. * 0.2);;\n'
                           f'let {effect}_silent = @Audio fn () -> '
                           f'{effect} {args}0.;;\n')
                if effect in ('echo', 'short_room'):
                    source += (f'let {effect}_impulse = @Audio fn () -> '
                               f'{effect} (trig 0 * 0.2);;\n')
        for rate in SAMPLE_RATES:
            for voice in voices:
                for freq in FREQUENCIES:
                    for duration in DURATIONS:
                        checks.append(
                            f'check_voice ({voice} {freq}. {duration}) '
                            f'{duration + TAIL_SECONDS} {rate}. {2 if voice == "string_pad" else 1};')
            if filename == 'synth-secrets/acoustic.ylc':
                for voice in ('kick', 'snare'):
                    checks.append(f'check_voice ({voice} ()) 1. {rate}. 1;')
            if filename == 'synth-recipes/advanced.ylc':
                checks.append(f'check_effect (vocoder_probe ()) {rate}. 1 1;')
                checks.append(f'check_effect (vocoder_silent ()) {rate}. 1 0;')
            if filename == 'synth-recipes/percussion.ylc':
                for voice in ('cymbal', 'hihat', 'cowbell', 'clave'):
                    for duration in DURATIONS:
                        checks.append(f'check_voice ({voice} {duration}) '
                                      f'{duration + TAIL_SECONDS} {rate}. 1;')
            if filename == 'synth-recipes/effects.ylc':
                for effect in EFFECTS:
                    checks.append(f'check_effect ({effect}_probe ()) {rate}. 1 1;')
                    checks.append(f'check_effect ({effect}_silent ()) {rate}. 1 0;')
                    if effect in ('echo', 'short_room'):
                        checks.append(f'check_effect ({effect}_impulse ()) {rate}. 1 2;')

        # Advance without a scheduler: playback renders offline through probe_play.
        demo_count = DEMO_COUNTS[Path(filename).name]
        checks += ['check_count 0;', 'let sequence = demo ();', 'check_count 0;']
        for step in range(demo_count):
            checks += ['match sequence () with | Some pause -> check_pause pause '
                       '| None -> check_count -1;', f'check_count {step + 1};']
        checks.append(f'match sequence () with | None -> check_count {demo_count} '
                      '| _ -> check_count -1;')

        marker = f'{filename}: passed'
        script = temp / 'probe.ylc'
        script.write_text(source + f'\nlet _ = dlopen "{library}";\n'
                          'let check_voice = extern fn Ptr -> Double -> Double -> Int -> ();\n'
                          'let check_effect = extern fn Ptr -> Double -> Int -> Int -> ();\n'
                          'let check_count = extern fn Int -> ();\n'
                          'let check_pause = extern fn Double -> ();\n'
                          + '\n'.join(checks) + f'\nprint "{marker}\\n";\n')
        output = run([str(ROOT / 'build/ylc'), '--base', str(ROOT), str(script)], temp)
        assert marker in output, output
        assert 'Error' not in output and 'Failed' not in output, output
        total_checks += len(checks)
        print(marker)
    print(f'{total_checks} render and coroutine checks passed')
