#!/usr/bin/env python3
"""Check native FM operators and render their JIT graphs without an audio device."""
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]


def run(args):
    result = subprocess.run(args, cwd=ROOT, capture_output=True, text=True, timeout=60)
    assert result.returncode == 0, result.stdout + result.stderr
    return result.stdout + result.stderr


with tempfile.TemporaryDirectory(prefix='ylc-fm-op-') as directory:
    temp = Path(directory)
    binary = temp / 'kernel_test'
    run(['cc', '-O3', '-ffunction-sections', '-fdata-sections', '-Ilang', '-Iengine',
         '-Ilibs/audio_jit', 'test/test_fm_op.c', '-Wl,--gc-sections', '-lm', '-o', str(binary)])
    print(run([str(binary)]), end='')
    helper = temp / 'probe.c'
    helper.write_text(r'''
#include "libs/engine/node.h"
#include <assert.h>
#include <math.h>

static const double sample_period = 1.0 / 48000.0;
static const double tolerance = 0.00001;

static void render(Node *node, int frame) {
  Node *inputs[MAX_INPUTS] = {0};
  for (int i = 0; i < node->num_inputs; i++) {
    inputs[i] = (Node *)node->connections[i].source_node_index;
  }
  node->frame_perform(node, node->state_ptr, inputs, frame, sample_period);
}

void compare(Node *actual, Node *reference) {
  assert(actual->output.layout == reference->output.layout);
  int size = actual->output.size < reference->output.size
      ? actual->output.size : reference->output.size;
  for (int frame = 0; frame < size; frame++) {
    render(actual, frame);
    render(reference, frame);
    for (int lane = 0; lane < actual->output.layout; lane++) {
      int index = frame * actual->output.layout + lane;
      assert(fabs(actual->output.buf[index] - reference->output.buf[index]) < tolerance);
    }
  }
}

void check_voice(Node *node) {
  for (int frame = 0; frame < node->output.size; frame++) {
    render(node, frame);
    for (int lane = 0; lane < node->output.layout; lane++) {
      assert(isfinite(node->output.buf[frame * node->output.layout + lane]));
    }
  }
}

/* Reference the manual's edges independently of the YLC branch expressions. */
void check_digitone(Node *node, int algorithm, double mix) {
  enum { C, A, B1, B2, COUNT };
  const unsigned c = 1 << C, a = 1 << A, b1 = 1 << B1, b2 = 1 << B2;
  const unsigned edges[8][COUNT] = {
      {a | b1, 0, b2, 0}, {a, 0, b2, 0}, {a, 0, a, a},
      {a, b1, b2, 0}, {a, b1 | b2, 0, b1},
      {a | b2, 0, a | b2, 0}, {a, 0, b2, 0}, {a, 0, 0, 0}};
  const int order[8][COUNT] = {
      {A, B2, B1, C}, {A, C, B2, B1}, {A, C, B2, B1},
      {B2, B1, A, C}, {B1, B2, A, C}, {A, B2, C, B1},
      {A, C, B2, B1}, {A, C, B2, B1}};
  const int feedback_op[] = {A, B2, A, B2, B1, A, A, B1};
  const unsigned x_mask[] = {c, c, c | b2, c, c, c, c | a, c | b2};
  const unsigned y_mask[] = {b1, b1, b1, b1, a, b1, b1 | b2, b1};
  const unsigned level_mask[] = {0, 0, 0, 0, 0, 0, a | b1 | b2, b1 | b2};
  const double frequency[] = {173., 259., 433., 601.};
  const double level[] = {1., 0.17, 0.23, 0.31};
  const double feedback = 0.04, tau = 6.283185307179586;
  double phase[COUNT] = {0}, output[COUNT] = {0};
  int index = algorithm - 1;

  for (int sample = 0; sample < 4096; ++sample) {
    double previous = output[feedback_op[index]];
    for (int step = 0; step < COUNT; ++step) {
      int destination = order[index][step];
      double modulation = destination == feedback_op[index] ? previous * feedback : 0.;
      for (int source = 0; source < COUNT; ++source) {
        if (edges[index][destination] & (1 << source)) {
          modulation += output[source] * level[source];
        }
      }
      output[destination] = sin(tau * (phase[destination] + modulation));
      phase[destination] += frequency[destination] * sample_period;
      phase[destination] -= floor(phase[destination]);
    }
    double x = 0., y = 0.;
    for (int op = 0; op < COUNT; ++op) {
      double value = output[op] * ((level_mask[index] & (1 << op)) ? level[op] : 1.);
      if (x_mask[index] & (1 << op)) {
        x += value;
      }
      if (y_mask[index] & (1 << op)) {
        y += value;
      }
    }
    int frame = sample % node->output.size;
    render(node, frame);
    assert(fabs(node->output.buf[frame] - (x * (1. - mix) + y * mix)) < 0.00005);
  }
}

void check_lifetime(Node *node) {
  double peak = 0.;
  for (int sample = 0; sample < 48000 && !node->trig_end; ++sample) {
    int frame = sample % node->output.size;
    render(node, frame);
    double value = node->output.buf[frame];
    assert(isfinite(value));
    peak = fmax(peak, fabs(value));
  }
  assert(peak > 0.001);
  assert(node->trig_end);
}

''')
    library = temp / 'probe.so'
    run(['cc', '-shared', '-fPIC', '-I', str(ROOT), str(helper), '-lm', '-o', str(library)])
    recipes = (ROOT / 'fm_recipes.ylc').read_text().replace(
        'open libs/audio_jit/DSP;',
        f'let _ = dlopen "{ROOT}/libs/audio_jit/libaudio_jit.so";\nopen libs/audio_jit/DSP_common;', 1)
    # Terminate the file's final REPL expression before adding probe declarations.
    if not recipes.rstrip().endswith(';'):
        recipes = recipes.rstrip() + ';\n'
    script = temp / 'probe.ylc'
    script.write_text("let play_node = fn node -> node;;\nlet play_pattern = fn delay pattern -> Ptr 0;;\n" + recipes + f'''
let _ = dlopen "{library}";
let compare = extern fn Ptr -> Ptr -> ();
let check_voice = extern fn Ptr -> ();
let check_digitone = extern fn Ptr -> Int -> Double -> ();
let check_lifetime = extern fn Ptr -> ();
let reference = @Audio fn freq modulation ->
  Math.sin (2. * Math.PI * (phasor freq + modulation))
;;
let expanded = @Audio fn () -> fm_op (~[220., 440.]) (~[0.25, -0.25]);;
let expected = @Audio fn () -> reference (~[220., 440.]) (~[0.25, -0.25]);;
let partial = @Audio fn freq ->
  let oscillator = fm_op freq;
  oscillator 0.25
;;
let chain = @Audio fn freq -> fm_op freq (fm_op (freq * 2.) 0. * 0.2);;
let chain_ref = @Audio fn freq -> reference freq (reference (freq * 2.) 0. * 0.2);;
let reverse_pm = @Audio fn () -> pm_osc -2.5 0.3 -440.;;
let reverse_pm_ref = @Audio fn () -> fm_op -440. (fm_op 1100. 0. * 0.3);;
compare (op 440. 0.25) (reference 440. 0.25);
compare (op -440. 0.25) (reference -440. 0.25);
compare (reverse_pm ()) (reverse_pm_ref ());
compare (expanded ()) (expected ());
compare (partial 440.) (reference 440. 0.25);
compare (chain 440.) (chain_ref 440.);
check_voice (epiano 440. 1.);
check_voice (stack_bass 110. 1.);
check_voice (bell 440. 1.);
check_voice (feedback_bass 110. 1. 0.06);
check_voice (growl 46.25 0.8 1.);
check_voice (laser 92.5 0.5 1.);
check_voice (metal_snare 180. 0.35 1.);
check_voice (reese_stab 46.25 0.8 1.);
check_voice (sub_impact 43.65 1. 1.);
check_voice (rubber_yelp 92.5 0.7 1.);
check_voice (modem_burst 185. 0.8 1.);
check_voice (cross_scream 110. 0.8 1.);
check_voice (broken_gong 130.81 1.5 1.);
check_voice (zipper 65.41 0.9 1.);
print "FM JIT graphs: passed\\n";
''')
    with script.open('a') as probe:
        for algorithm in range(1, 9):
            for mix in (0., 0.37, 1.):
                probe.write(f'check_digitone (Digitone.routing {algorithm}. '
                            f'173. 259. 433. 601. 0.17 0.23 0.31 0.04 {mix}) '
                            f'{algorithm} {mix};\n')
            probe.write(f'check_lifetime (Digitone.node [("algorithm", {algorithm}.), '
                        '("dur", 0.01), ("release", 0.02)]);\n')
        probe.write('print "Digitone topologies: passed\\n";\n')
    result = run([str(ROOT / 'build/ylc'), '--base', str(ROOT), str(script)])
    assert 'FM JIT graphs: passed' in result, result
    assert 'Digitone topologies: passed' in result, result
    assert 'Error' not in result and 'Failed' not in result, result
    print('FM JIT graphs: passed')
    print('Digitone topologies: passed')

    # Exercise each standalone routing and its composition inside a new synth.
    standalone = (ROOT / 'dn2.ylc').read_text().replace(
        'open libs/audio_jit/DSP;',
        f'let _ = dlopen "{ROOT}/libs/audio_jit/libaudio_jit.so";\nopen libs/audio_jit/DSP_common;', 1)
    script.write_text('let play_node = fn node -> node;;\n' + standalone + f'''
let _ = dlopen "{library}";
let check_digitone = extern fn Ptr -> Int -> Double -> ();
let check_lifetime = extern fn Ptr -> ();
check_lifetime (pluck 173. 0.01);
''')
    with script.open('a') as probe:
        for algorithm in range(1, 9):
            for mix in (0., 0.37, 1.):
                probe.write(f'check_digitone (Digitone.algo{algorithm} '
                            f'173. 259. 433. 601. 0.17 0.23 0.31 0.04 {mix}) '
                            f'{algorithm} {mix};\n')
        probe.write('print "Standalone DN2 routings: passed\\n";\n')
    result = run([str(ROOT / 'build/ylc'), '--base', str(ROOT), str(script)])
    assert 'Standalone DN2 routings: passed' in result, result
    assert 'Error' not in result and 'Failed' not in result, result
    print('Standalone DN2 routings: passed')
