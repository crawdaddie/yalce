#!/usr/bin/env python3
"""Check A4 waveforms, tuning, sync, filters and composed voices without a device."""
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]


def run(args):
    result = subprocess.run(args, cwd=ROOT, capture_output=True, text=True, timeout=90)
    assert result.returncode == 0, result.stdout + result.stderr
    return result.stdout + result.stderr


with tempfile.TemporaryDirectory(prefix='ylc-a4-') as directory:
    temp = Path(directory)
    helper = temp / 'probe.c'
    helper.write_text(r'''
#include "libs/engine/node.h"
#include <assert.h>
#include <math.h>
#include <stdio.h>

static const double sample_period = 1. / 48000.;
static const double tolerance = 0.00001;

static double frame(Node *node, int sample) {
  Node *inputs[MAX_INPUTS] = {0};
  int offset = sample % node->output.size;
  for (int i = 0; i < node->num_inputs; ++i) {
    inputs[i] = (Node *)node->connections[i].source_node_index;
  }
  node->frame_perform(node, node->state_ptr, inputs, offset, sample_period);
  double value = node->output.buf[offset];
  if (!isfinite(value)) {
    fprintf(stderr, "Non-finite %s at sample %d\n", node->meta, sample);
  }
  assert(isfinite(value));
  return value;
}

void constant(Node *node, double expected) {
  for (int i = 0; i < 512; ++i) {
    assert(fabs(frame(node, i) - expected) < tolerance);
  }
}

void settled(Node *node, double expected) {
  double value = 0.;
  for (int i = 0; i < 4096; ++i) {
    value = frame(node, i);
  }
  if (fabs(value - expected) >= tolerance) {
    fprintf(stderr, "%s settled=%g expected=%g\n", node->meta, value, expected);
  }
  assert(fabs(value - expected) < tolerance);
}

void check_peak(Node *node) {
  double z1 = 0., z2 = 0.;
  double g = tan(3.141592653589793 * 1800. * sample_period);
  double k = 1. / 1.2;
  double a = 1. / (1. + g * (g + k));
  for (int i = 0; i < 4096; ++i) {
    double band = a * (z1 + g * (1. - z2));
    double low = z2 + g * band;
    double high = 1. - k * band - low;
    z1 = 2. * band - z1;
    z2 = 2. * low - z2;
    double expected = low - high;
    double actual = frame(node, i);
    if (fabs(actual - expected) >= tolerance) {
      fprintf(stderr, "Peak sample %d: %g expected %g\n", i, actual, expected);
    }
    assert(fabs(actual - expected) < tolerance);
  }
}

void compare(Node *left, Node *right) {
  for (int i = 0; i < 4096; ++i) {
    assert(fabs(frame(left, i) - frame(right, i)) < tolerance);
  }
}

void check_pulse(Node *node, double frequency, double duty) {
  for (int i = 0; i < 4096; ++i) {
    double phase = fmod(i * frequency * sample_period, 1.);
    double expected = phase < duty ? 1. : -1.;
    double actual = frame(node, i);
    assert(fabs(fabs(actual) - 1.) < tolerance);
    /* Floating-point phase accumulation may place an exact edge on either side. */
    const double edge_tolerance = 1e-10;
    if (phase < edge_tolerance || 1. - phase < edge_tolerance ||
        fabs(phase - duty) < edge_tolerance) {
      continue;
    }
    assert(fabs(actual - expected) < tolerance);
  }
}

void check_sync(Node *node) {
  const int period = 128; /* 375 Hz at 48 kHz. */
  double previous[128];
  for (int i = 0; i < period; ++i) {
    previous[i] = frame(node, i);
  }
  for (int i = period; i < period * 8; ++i) {
    assert(fabs(frame(node, i) - previous[i % period]) < tolerance);
  }
}

double rms(Node *node) {
  const int warmup = 4096, measured = 8192;
  double energy = 0.;
  for (int i = 0; i < warmup + measured; ++i) {
    double value = frame(node, i);
    if (i >= warmup) {
      energy += value * value;
    }
  }
  return sqrt(energy / measured);
}

void quieter(Node *quiet, Node *loud, double ratio) {
  assert(rms(quiet) < rms(loud) * ratio);
}

void bounded(Node *node) {
  double peak = 0.;
  for (int i = 0; i < 8192; ++i) {
    peak = fmax(peak, fabs(frame(node, i)));
  }
  assert(peak > 0.00001 && peak < 10.);
}

void voice(Node *node) {
  double peak = 0.;
  for (int i = 0; i < 48000 && !node->trig_end; ++i) {
    peak = fmax(peak, fabs(frame(node, i)));
  }
  if (!(peak > 0.00001 && peak < 2.)) {
    fprintf(stderr, "%s peak=%g ended=%d\n", node->meta, peak, node->trig_end);
  }
  assert(peak > 0.00001 && peak < 2.);
  assert(node->trig_end);
}
''')
    library = temp / 'probe.so'
    run(['cc', '-shared', '-fPIC', '-I', str(ROOT), str(helper), '-lm', '-o', str(library)])
    source = (ROOT / 'a4.ylc').read_text().replace(
        'open libs/audio_jit/DSP;',
        f'let _ = dlopen "{ROOT}/libs/audio_jit/libaudio_jit.so";\nopen libs/audio_jit/DSP_common;', 1)
    script = temp / 'probe.ylc'
    script.write_text('let play_node = fn node -> node;;\n' + source + f'''
let _ = dlopen "{library}";
let constant = extern fn Ptr -> Double -> ();
let compare = extern fn Ptr -> Ptr -> ();
let check_pulse = extern fn Ptr -> Double -> Double -> ();
let check_sync = extern fn Ptr -> ();
let quieter = extern fn Ptr -> Ptr -> Double -> ();
let bounded = extern fn Ptr -> ();
let voice = extern fn Ptr -> ();
let settled = extern fn Ptr -> Double -> ();
let check_peak = extern fn Ptr -> ();
let ladder_dc = @Audio fn () -> Filter.ladder 700. 0. 1. 1.;;
settled (ladder_dc ()) (Math.tanh 1.);
check_peak (A4.pk 1800. 1.2 1.);

voice (A4.bass 55. 0.8 0. 0.6 700. 0.4 -0.2);

constant (A4.tune 220. 12. 0.6) 440.6;
constant (A4.tune 220. 0. -300.) 0.;
constant (A4.am 0.75 -1. 1.) 0.;
constant (A4.am 0.75 1. 1.) 0.75;
constant (A4.am 0.75 -1. 0.) 0.75;
constant (A4.am 0.75 -1. 0.5) 0.375;
constant (A4.pulse 375. -1.) 0.;
constant (A4.pulse 375. 1.) 0.;
constant (A4.transistor 375. -1.) 0.;
constant (A4.transistor 375. 1.) 0.;
constant (A4.fade 0.) 1.;

let ramp = @Audio fn freq -> 2. * phasor freq - 1.;;
let triangle_ref = @Audio fn freq -> 1. - 4. * A4.magnitude (phasor freq - 0.5);;
let reverse_ramp = @Audio fn freq -> 1. - 2. * phasor freq;;
compare (A4.saw 375. 0.) (ramp 375.);
compare (A4.saw 375. 1.) (ramp 375.);
compare (A4.triangle 375. 0.) (triangle_ref 375.);
compare (A4.triangle 375. 1.) (reverse_ramp 375.);
check_pulse (A4.sub_oct 375.) 187.5 0.5;
check_pulse (A4.sub_two_oct 375.) 93.75 0.5;
check_pulse (A4.sub_two_pulse 375.) 93.75 0.25;
check_pulse (A4.sub_fifth 375.) 250. (1. / 3.);
check_sync (A4.sync_saw 375. 600. 1. 0.);
compare (A4.sync_saw 375. 600. 0. 0.) (A4.saw 600. 0.);

let moving = @Audio fn () -> A4.pulse 173. (A4.pwm 0. 3. 0.8);;
bounded (moving ());
bounded (A4.transistor 173. 0.2);
bounded (A4.sync_pulse 173. 417. 0.6 0.2);
voice (A4.bass 55. 0.03 0. 0.6 700. 0.4 -0.2);
voice (A4.sync_lead 110. 0.03 19. 1. 4000.);
voice (A4.am_bell 220. 0.1 2.73 1.);
let feedback = @Audio fn () ->
  A4.feedback_filter1 800. 0.5 -0.3 0.5 (A4.saw 110. 0.)
;;
bounded (feedback ());
''')
    with script.open('a') as probe:
        for name in ('lp2', 'lp1', 'bp', 'hp1', 'hp2', 'bs', 'pk'):
            probe.write(f'let test_{name} = @Audio fn freq -> '
                        f'A4.{name} 1000. 1. (sin_osc freq);;\n')
            probe.write(f'bounded (test_{name} 400.);\n')
        for color in (-1., -0.5, 0., 0.5, 1.):
            probe.write(f'bounded (A4.noise 0. {color} 0.);\n')
        probe.write('''
bounded (A4.noise 3000. 0. 0.2);
bounded (A4.noise 3000. 0. -0.2);
quieter (test_lp2 10000.) (test_lp2 100.) 0.03;
quieter (test_hp2 100.) (test_hp2 10000.) 0.03;
quieter (test_bp 100.) (test_bp 1000.) 0.2;
quieter (test_bs 1000.) (test_bs 100.) 0.01;
quieter (test_pk 100.) (test_pk 1000.) 0.7;
quieter (test_lp2 5000.) (test_lp1 5000.) 0.3;
quieter (test_hp2 200.) (test_hp1 200.) 0.3;
print "A4 components: passed\\n";
''')
    log = run([str(ROOT / 'build/ylc'), '--base', str(ROOT), str(script)])
    assert 'A4 components: passed' in log, log
    assert 'Error' not in log and 'Failed' not in log, log
    print('A4 components: passed')
