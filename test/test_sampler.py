#!/usr/bin/env python3
"""Check persistent sampler controls and one-shot cleanup without a device."""
from pathlib import Path
import struct
import subprocess
import tempfile
import wave

ROOT = Path(__file__).resolve().parents[1]
RATE = 48000


def run(args):
    result = subprocess.run(args, cwd=ROOT, capture_output=True, text=True, timeout=60)
    assert result.returncode == 0, result.stdout + result.stderr
    return result.stdout + result.stderr


with tempfile.TemporaryDirectory(prefix='ylc-sampler-') as directory:
    temp = Path(directory)
    sample = temp / 'sample.wav'
    with wave.open(str(sample), 'wb') as wav:
        wav.setnchannels(1)
        wav.setsampwidth(2)
        wav.setframerate(RATE)
        wav.writeframes(struct.pack('<4h', 8192, 16384, -8192, -16384))

    stereo_sample = temp / 'stereo.wav'
    with wave.open(str(stereo_sample), 'wb') as wav:
        wav.setnchannels(2)
        wav.setsampwidth(2)
        wav.setframerate(RATE)
        wav.writeframes(struct.pack('<8h', 8192, -4096, 16384, -8192,
                                    -8192, 4096, -16384, 8192))

    helper = temp / 'probe.c'
    helper.write_text(r'''
#include "libs/engine/node.h"
#include <assert.h>
#include <math.h>

static const double spf = 1. / 48000.;
static const double tolerance = 0.00001;

static double frame(Node *node, int index) {
  Node *inputs[MAX_INPUTS] = {0};
  int offset = index % node->output.size;
  for (int i = 0; i < node->num_inputs; i++) {
    inputs[i] = (Node *)node->connections[i].source_node_index;
  }
  node->frame_perform(node, node->state_ptr, inputs, offset, spf);
  for (int lane = 0; lane < node->output.layout; lane++) {
    assert(isfinite(node->output.buf[offset * node->output.layout + lane]));
  }
  return node->output.buf[offset * node->output.layout];
}

static void control(Node *node, int input, double value) {
  Node *inlet = (Node *)node->connections[input].source_node_index;
  assert(inlet && inlet->output.buf);
  for (int i = 0; i < inlet->output.size; i++) {
    inlet->output.buf[i] = value;
  }
}

void check_core(Node *node, double direction) {
  const double forward[] = {0.25, 0.5, -0.25, -0.5};
  const double reverse[] = {-0.25, 0.5, 0.25, -0.5};
  const double *expected = direction > 0. ? forward : reverse;
  assert(node->output.layout == 1 && node->num_inputs == 5);
  for (int i = 0; i < 4; i++) {
    assert(fabs(frame(node, i) - expected[i] * 0.25) < tolerance);
  }

  /* Silence must leave the voice alive for the next external trigger. */
  control(node, 3, 0.);
  control(node, 4, 0.);
  for (int i = 4; i < 16; i++) {
    assert(frame(node, i) == 0. && !node->trig_end);
  }
  control(node, 3, 1.);
  control(node, 4, 0.5);
  assert(fabs(frame(node, 16) - expected[0] * 0.25) < tolerance);
  assert(!node->trig_end);
}

void check_filter(Node *dry, Node *wet) {
  double dry_energy = 0., wet_energy = 0.;
  for (int i = 0; i < 2048; i++) {
    double a = frame(dry, i), b = frame(wet, i);
    dry_energy += a * a;
    wet_energy += b * b;
    assert(!wet->trig_end);
  }
  assert(wet_energy < dry_energy * 0.01);
}

void check_repeat(Node *node) {
  double late_peak = 0.;
  for (int i = 0; i < 2048; i++) {
    double value = frame(node, i);
    assert(!node->trig_end);
    if (i > 1440) {
      late_peak = fmax(late_peak, fabs(value));
    }
    if (i > 240 && i < 400) {
      assert(value == 0.);
    }
  }
  assert(late_peak > tolerance);
}

void check_voice(Node *node, double position) {
  double peak = 0.;
  assert(node->output.layout == 2);
  for (int i = 0; i < 2048 && !node->trig_end; i++) {
    double left = frame(node, i);
    double right = node->output.buf[(i % node->output.size) * 2 + 1];
    peak = fmax(peak, fmax(fabs(left), fabs(right)));
    assert(fabs(position == 0. ? right : left) < tolerance);
    if (i < 480) {
      assert(!node->trig_end);
    }
  }
  assert(peak > tolerance && node->trig_end);
}

void check_stereo(Node *reference, Node *stereo, double right_scale) {
  double peak = 0.;
  assert(stereo->output.layout == 2);
  for (int i = 0; i < 2048; i++) {
    /* Exercise silence and restart on the persistent core's signal inputs. */
    if (reference->num_inputs == 5 && (i == 16 || i == 32)) {
      double value = i == 16 ? 0. : 1.;
      control(reference, 3, value);
      control(reference, 4, value);
      control(stereo, 3, value);
      control(stereo, 4, value);
    }
    double expected = frame(reference, i);
    double left = frame(stereo, i);
    double right = stereo->output.buf[(i % stereo->output.size) * 2 + 1];
    assert(fabs(left - expected) < tolerance);
    assert(fabs(right - expected * right_scale) < tolerance);
    assert(reference->trig_end == stereo->trig_end);
    peak = fmax(peak, fabs(left));
    if (stereo->trig_end) {
      break;
    }
  }
  assert(peak > tolerance);
}
''')
    library = temp / 'probe.so'
    run(['cc', '-shared', '-fPIC', '-I', str(ROOT), str(helper), '-lm', '-o', str(library)])
    source = (ROOT / 'Sampler.ylc').read_text().replace(
        'open libs/audio_jit/DSP;',
        f'let _ = dlopen "{ROOT}/libs/audio_jit/libaudio_jit.so";\nopen libs/audio_jit/DSP_common;', 1)
    script = temp / 'probe.ylc'
    script.write_text(source + f'''
let _ = dlopen "{library}";
let check_core = extern fn Ptr -> Double -> ();
let check_filter = extern fn Ptr -> Ptr -> ();
let check_repeat = extern fn Ptr -> ();
let check_voice = extern fn Ptr -> Double -> ();
let check_stereo = extern fn Ptr -> Ptr -> Double -> ();
let buffer = SF.load_ref "{sample}";
let stereo_buffer = SF.load_ref "{stereo_sample}";
let mono = @Audio fn buffer ->
  let t = trig 100.;
  let env = t |> rect 0.002 |> adsr 0. 0. 1. 0.001;
  core buffer 1. 0. 0.5 t env
;;
check_repeat (mono buffer);
check_core (core buffer 1. 0. 0.5 1. 0.5) 1.;
check_core (core buffer -1. 0.5 0.5 1. 0.5) -1.;
check_filter (core buffer 1. 0. 1. 1. 1.)
  (filtered_core buffer 1. 0. 1. 500. 0.707 1. 1.);
check_voice (shaped buffer 0.01 1. 0. 0.5 0.001 0.001 0.5 0.002 0.) 0.;
check_voice (filtered buffer 0.01 1. 0. 0.5 0.001 0.001 0.5 0.002 500. 0.707 1.) 1.;
check_stereo (core buffer 1. 0. 0.5 1. 1.)
  (core_stereo stereo_buffer 1. 0. 0.5 1. 1.) -0.5;
check_stereo (core buffer -1. 0.5 0.5 1. 1.)
  (core_stereo stereo_buffer -1. 0.5 0.5 1. 1.) -0.5;
check_stereo (core buffer 1. 0. 0.5 1. 1.)
  (core_stereo buffer 1. 0. 0.5 1. 1.) 1.;
check_stereo (filtered_core buffer 1. 0. 0.5 500. 0.707 1. 1.)
  (filtered_core_stereo stereo_buffer 1. 0. 0.5 500. 0.707 1. 1.) -0.5;
check_stereo (shaped buffer 0.01 1. 0. 0.5 0.001 0.001 0.5 0.002 0.)
  (shaped_stereo stereo_buffer 0.01 1. 0. 0.5 0.001 0.001 0.5 0.002) -0.5;
check_stereo (filtered buffer 0.01 1. 0. 0.5 0.001 0.001 0.5 0.002 500. 0.707 0.)
  (filtered_stereo stereo_buffer 0.01 1. 0. 0.5 0.001 0.001 0.5 0.002 500. 0.707) -0.5;
print "sampler checks passed\\n";
''')
    log = run([str(ROOT / 'build/ylc'), '--base', str(ROOT), str(script)])
    assert 'sampler checks passed' in log, log
    print('Sampler controls, retriggering, filtering and cleanup: passed')
