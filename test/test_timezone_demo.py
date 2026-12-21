"""Check the demo's module imports without opening audio or scheduling playback."""
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
with tempfile.TemporaryDirectory(prefix='ylc-timezone-demo-') as tmp:
    tmp = Path(tmp)
    dsp = (ROOT / 'test/fixtures/audio_jit/DSP_noinit.ylc').read_text().replace(
        '../../../libs/audio_jit/libaudio_jit.so', str(ROOT / 'libs/audio_jit/libaudio_jit.so'))
    dsp = dsp.replace('let play_node = fn p -> p;', 'let play_node = extern fn Ptr -> Ptr;')
    helper = tmp / 'helper.c'
    library = tmp / 'helper.so'
    helper.write_text(r'''
#include "libs/engine/engine_core.h"
#include <assert.h>
#include <math.h>

enum { DEMO_RATE = 48000, DEMO_SECONDS = 6, DEMO_WARMUP = 3 };

void *demo_node(void *node) { return node; }
void *demo_send(void *target, void *node) { return node; }

int demo_init(void) {
  init_ctx();
  get_audio_ctx()->sample_rate = DEMO_RATE;
  get_audio_ctx()->spf = 1. / DEMO_RATE;
  return 0;
}

double demo_energy(NodeRef node) {
  NodeRef buffer = render_to_buf(DEMO_RATE * DEMO_SECONDS, node);
  assert(buffer && buffer->output.layout == 2);
  double energy = 0.;
  for (int i = DEMO_RATE * DEMO_WARMUP; i < DEMO_RATE * DEMO_SECONDS; i++) {
    double sample = buffer->output.buf[i * buffer->output.layout];
    assert(isfinite(sample));
    energy += sample * sample;
  }
  return energy;
}
''')
    subprocess.run([
        'cc', '-shared', '-fPIC', '-I', str(ROOT), str(helper),
        '-L', str(ROOT / 'libs/engine/build'), '-lyalce_synth', '-lm',
        f'-Wl,-rpath,{ROOT / "libs/engine/build"}', '-o', str(library),
    ], check=True)
    dsp += f'\nlet _ = dlopen "{library}";\n'
    dsp += 'let demo_node = extern fn Ptr -> Ptr;\n'
    dsp += 'let demo_send = extern fn Ptr -> Ptr -> Ptr;\n'
    dsp += 'let demo_init = extern fn () -> Int;\n'
    dsp += 'let demo_energy = extern fn Ptr -> Double;\n'
    dsp += 'let set_input_scalar = extern fn Ptr -> Int -> Double -> Ptr;\n'
    dsp += '\nlet play_into = extern fn Ptr -> Ptr -> Ptr;\n'
    dsp += 'let (~>) = fn node target -> play_into target node;;\n'
    (tmp / 'DSP.ylc').write_text(dsp)
    (tmp / 'Timezone.ylc').write_text((ROOT / 'libs/audio_jit/Timezone.ylc').read_text())
    (tmp / 'Sampler.ylc').write_text((ROOT / 'Sampler.ylc').read_text().replace(
        'open libs/audio_jit/DSP;', 'open DSP;'))
    source = (ROOT / 'timezone_demo.ylc').read_text().replace(
        'open libs/audio_jit/DSP;', 'open DSP;').replace(
        'open libs/audio_jit/Timezone;', 'open Timezone;').replace(
        '|> play_pattern 0.;', ';').replace('|> play_node;', '|> demo_node;').replace(
        'play_into room', 'demo_send room')
    source += '''
demo_init ();
let demo_probe = @Audio fn amount frequency ->
  shimmer_space 4. amount (sin_osc 500. * 0.05)
    |> Filter.bpf frequency 30.
;;
let demo_cosmic_probe = @Audio fn frequency ->
  cosmic_space 4. (sin_osc 500. * 0.05)
    |> Filter.bpf frequency 30.
;;
let without_shimmer = demo_energy (demo_cosmic_probe 1000.);
let default_octave = demo_energy (demo_probe 0.8 1000.);
let default_fundamental = demo_energy (demo_probe 0.8 500.);
let with_shimmer = demo_energy (demo_probe 1. 1000.);
let fundamental = demo_energy (demo_probe 1. 500.);
print `octave-ratio={with_shimmer / fundamental}\\n`;
# Require an octave no more than 20 dB below the fundamental, including dry audio.
print `demo-shimmer-default={default_octave >= default_fundamental * 0.01}\\n`;
print `demo-shimmer={with_shimmer >= fundamental * 0.01 && with_shimmer > without_shimmer * 2.}\\n`;
'''
    path = tmp / 'demo.ylc'
    path.write_text(source)
    result = subprocess.run([
        ROOT / 'build/ylc', '--verify-ir', '--base', ROOT, path,
    ], cwd=ROOT, text=True, capture_output=True, timeout=90)
    assert result.returncode == 0, (result.returncode, result.stdout + result.stderr)
    assert 'demo-shimmer-default=True' in result.stdout, result.stdout + result.stderr
    assert 'demo-shimmer=True' in result.stdout, result.stdout + result.stderr
    print('TIMEZONE demo imports, drum patterns, and octave output passed')
