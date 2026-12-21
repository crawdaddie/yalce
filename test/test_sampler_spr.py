"""Retrigger playback within a fixed voice lifetime, without audio hardware."""
from array import array
from pathlib import Path
import subprocess
import tempfile
import wave

ROOT = Path(__file__).resolve().parents[1]
RATE = 48000
STEP_DURATION = 0.125 * 0.7
HELPER = r'''
#include "libs/engine/engine_core.h"
#include <assert.h>
#include <math.h>

enum { SAMPLE_RATE = 48000, FRAME_TOLERANCE = 3 };

int sampler_init(void) {
  init_ctx();
  get_audio_ctx()->sample_rate = SAMPLE_RATE;
  get_audio_ctx()->spf = 1. / SAMPLE_RATE;
  return 0;
}

int sampler_check(NodeRef node, double duration, int expected_repeats) {
  NodeRef inputs[MAX_INPUTS] = {0};
  assert(node && node->frame_perform && node->output.layout == 1);
  for (int i = 0; i < node->num_inputs; i++) {
    inputs[i] = (NodeRef)node->connections[i].source_node_index;
  }

  const int deadline = (int)llround(duration * SAMPLE_RATE);
  const double reset_drop = 0.005;
  int ended = -1;
  int repeats = 0;
  double previous = 0.;
  for (int i = 0; i < SAMPLE_RATE / 4; i++) {
    node->frame_perform(node, node->state_ptr, inputs, 0, 1. / SAMPLE_RATE);
    double sample = node->output.buf[0];
    assert(isfinite(sample));
    if (node->trig_end) {
      assert(sample == 0.);
      ended = i;
      break;
    }
    assert(sample >= 0.24 && sample <= 0.76);
    if (sample < previous - reset_drop) {
      repeats++;
    }
    previous = sample;
  }

  assert(ended >= deadline && ended <= deadline + FRAME_TOLERANCE);
  assert(repeats == expected_repeats);
  return 0;
}
'''

with tempfile.TemporaryDirectory(prefix='ylc-sampler-') as tmp:
    tmp = Path(tmp)
    sample_path = tmp / 'ramp.wav'
    # A ramp makes each playback restart observable as a downward step.
    samples = array('h', (round((0.25 + 0.5 * i / RATE) * 32767)
                          for i in range(RATE)))
    with wave.open(str(sample_path), 'wb') as out:
        out.setnchannels(1)
        out.setsampwidth(2)
        out.setframerate(RATE)
        out.writeframes(samples.tobytes())
    (tmp / 'helper.c').write_text(HELPER)
    library = tmp / 'helper.so'
    subprocess.run([
        'cc', '-shared', '-fPIC', '-I', str(ROOT), str(tmp / 'helper.c'),
        '-L', str(ROOT / 'libs/engine/build'), '-lyalce_synth', '-lm',
        f'-Wl,-rpath,{ROOT / "libs/engine/build"}', '-o', str(library),
    ], check=True)
    (tmp / 'Sampler.ylc').write_text((ROOT / 'Sampler.ylc').read_text().replace(
        'open libs/audio_jit/DSP;', 'open test/fixtures/audio_jit/DSP_noinit;'))
    source = f'''
open test/fixtures/audio_jit/DSP_noinit;
import libs/audio_jit/SF;
import Sampler;
let _ = dlopen "{library}";
let sampler_init = extern fn () -> Int;
let sampler_check = extern fn Ptr -> Double -> Int -> Int;
sampler_init ();
let buffer = SF.load_ref "{sample_path}";
'''
    for rate, repeats in ((0, 0), (8, 0), (16, 1), (32, 2)):
        for duration in (0.01, STEP_DURATION):
            expected = repeats if duration == STEP_DURATION else 0
            source += (f'sampler_check (Sampler.spr buffer {duration} 1. 0. {rate}.) '
                       f'{duration} {expected};\n')
    path = tmp / 'test.ylc'
    path.write_text(source)
    result = subprocess.run([
        ROOT / 'build/ylc', '--verify-ir', '--base', ROOT, path,
    ], cwd=ROOT, text=True, capture_output=True, timeout=60)
    assert result.returncode == 0, (result.returncode, result.stdout + result.stderr)
    print('Sampler retriggers and fixed voice cutoff passed')
