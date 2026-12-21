#!/usr/bin/env python3
"""Render drum voices without an audio device."""
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]


def run(args):
    result = subprocess.run(args, cwd=ROOT, capture_output=True, text=True, timeout=60)
    output = result.stdout + result.stderr
    assert result.returncode == 0, output
    return output


with tempfile.TemporaryDirectory(prefix='ylc-cymbal-') as directory:
    temp = Path(directory)
    helper = temp / 'probe.c'
    helper.write_text(r'''
#include "libs/engine/node.h"
#include <assert.h>
#include <math.h>

void check_cymbal(Node *node, double duration, double rate, double tail_ratio) {
  assert(node && node->frame_perform && node->output.layout == 1);
  Node *inputs[MAX_INPUTS] = {0};
  for (int i = 0; i < node->num_inputs; i++) {
    inputs[i] = (Node *)node->connections[i].source_node_index;
  }

  const int end = (int)(duration * rate);
  const int frames = (int)((duration + 0.02) * rate);
  const double min_energy = 0.000001;
  double early = 0.0;
  double late = 0.0;
  for (int i = 0; i < frames; i++) {
    int frame = i % node->output.size;
    node->frame_perform(node, node->state_ptr, inputs, frame, 1.0 / rate);
    double sample = node->output.buf[frame];
    assert(isfinite(sample) && fabs(sample) < 1.0);
    if (i < end / 4) {
      early += sample * sample;
      assert(!node->trig_end);
    }
    if (i >= 3 * end / 4 && i < end) {
      late += sample * sample;
    }
  }
  assert(early > min_energy && late < early);
  assert(late > early * tail_ratio);
  assert(node->trig_end);
  assert(fabs(node->output.buf[(frames - 1) % node->output.size]) < min_energy);
}
''')
    library = temp / 'probe.so'
    run(['cc', '-shared', '-fPIC', '-I', str(ROOT), str(helper), '-lm', '-o', str(library)])
    source = (ROOT / 'drums.ylc').read_text().replace(
        'open libs/audio_jit/DSP;',
        f'let _ = dlopen "{ROOT}/libs/audio_jit/libaudio_jit.so";\n'
        'open libs/audio_jit/DSP_common;\n'
        'let play_node = fn node -> node;;\n'
        'let play_pattern = fn delay pattern -> Ptr 0;;', 1)
    script = temp / 'probe.ylc'
    script.write_text(source.rstrip() + f''';
let _ = dlopen "{library}";
let check_cymbal = extern fn Ptr -> Double -> Double -> Double -> ();
# Cymbal's steeper envelope is intentional; Cymbal2 keeps a longer audible tail.
let min_tail_ratio = 0.001;
check_cymbal (Bell.node ([])) 4. 48000. 0.;
check_cymbal (Bell.node ([("freq", 293.66), ("dur", 1.)])) 1. 44100. 0.;
check_cymbal (Hihat.node ([])) 0.08 48000. 0.;
check_cymbal (Hihat.node ([("dur", 0.5), ("vel", 1.)])) 0.5 44100. 0.;
check_cymbal (Cowbell.node ([])) 0.25 48000. 0.;
check_cymbal (Cowbell.node ([("dur", 0.5)])) 0.5 44100. 0.;
check_cymbal (Cowbell2.node ([])) 0.25 48000. 0.;
check_cymbal (Cowbell2.node ([("dur", 0.5)])) 0.5 44100. 0.;
check_cymbal (Kick2.node ([])) 0.45 48000. 0.;
check_cymbal (Kick2.node ([("freq", 40.), ("dur", 0.1)])) 0.1 48000. 0.;
check_cymbal (Kick2.node ([("freq", 90.), ("dur", 0.8)])) 0.8 44100. 0.;
check_cymbal (Cymbal.node ([])) 1.5 48000. 0.;
check_cymbal (Cymbal.node ([("dur", 0.1)])) 0.1 48000. 0.;
check_cymbal (Cymbal.node ([("dur", 1.5)])) 1.5 44100. 0.;
check_cymbal (Cymbal2.node ([])) 1.5 48000. min_tail_ratio;
check_cymbal (Cymbal2.node ([("dur", 0.1)])) 0.1 48000. 0.;
check_cymbal (Cymbal2.node ([("dur", 1.5)])) 1.5 44100. min_tail_ratio;
check_cymbal (Snare.node ([])) 0.3 48000. 0.;
check_cymbal (Snare.node ([("dur", 0.1), ("vel", 0.2)])) 0.1 48000. 0.;
check_cymbal (Snare.node ([("dur", 0.6), ("vel", 1.)])) 0.6 44100. 0.;
check_cymbal (Snare2.node ([])) 0.25 48000. 0.;
check_cymbal (Snare2.node ([("dur", 0.1), ("vel", 0.2)])) 0.1 48000. 0.;
check_cymbal (Snare2.node ([("dur", 0.6), ("vel", 1.)])) 0.6 44100. 0.;
print "Cymbal render: passed\\n";
''')
    output = run([str(ROOT / 'build/ylc'), '--base', str(ROOT), str(script)])
    assert 'Cymbal render: passed' in output, output
    assert 'Error' not in output and 'Failed' not in output, output
    print('Cymbal render: passed')
