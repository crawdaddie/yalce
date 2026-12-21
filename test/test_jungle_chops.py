#!/usr/bin/env python3
"""Render the real break through the sequencer's control updates, without audio I/O."""
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]


def run(args):
    result = subprocess.run(args, cwd=ROOT, capture_output=True, text=True, timeout=30)
    assert result.returncode == 0, result.stdout + result.stderr
    return result.stdout + result.stderr


with tempfile.TemporaryDirectory() as directory:
    temp = Path(directory)
    helper = temp / 'probe.c'
    helper.write_text(r'''
#include "libs/engine/node.h"
#include <assert.h>
#include <math.h>
#include <stdio.h>

Node *probe_scalar(Node *node, int index, double value) {
  assert(index >= 0 && index < node->num_inputs);
  Node *input = (Node *)node->connections[index].source_node_index;
  assert(input && input->output.buf);
  for (int i = 0; i < input->output.size; i++) {
    input->output.buf[i] = value;
  }
  return node;
}

Node *probe_trigger(Node *node, int index) {
  probe_scalar(node, index, 0.0);
  Node *input = (Node *)node->connections[index].source_node_index;
  input->output.buf[0] = 1.0;
  return node;
}

void probe_render(Node *node) {
  Node *inputs[MAX_INPUTS] = {0};
  for (int i = 0; i < node->num_inputs; i++) {
    inputs[i] = (Node *)node->connections[i].source_node_index;
  }
  double energy = 0.0;
  for (int frame = 0; frame < node->output.size; frame++) {
    node->frame_perform(node, node->state_ptr, inputs, frame, 1.0 / 48000.0);
    for (int channel = 0; channel < node->output.layout; channel++) {
      double sample = node->output.buf[frame * node->output.layout + channel];
      assert(isfinite(sample));
      energy += sample * sample;
    }
  }
  assert(energy > 0.000001);
  puts("Audible chop rendered");
}
''')
    library = temp / 'probe.so'
    run(['cc', '-shared', '-fPIC', '-I', str(ROOT), str(helper), '-lm', '-o', str(library)])
    source = (ROOT / 'jungle_chops.ylc').read_text().split('let order =')[0]
    source = source.replace('open libs/audio_jit/DSP;', f'''
let _ = dlopen "{ROOT}/libs/audio_jit/libaudio_jit.so";
let _ = dlopen "{library}";
open libs/audio_jit/DSP_common;
let probe_scalar = extern fn Ptr -> Int -> Double -> Ptr;
let probe_trigger = extern fn Ptr -> Int -> Ptr;
let probe_render = extern fn Ptr -> ();
''', 1)
    source = source.replace('set_input_scalar node', 'probe_scalar node').replace('set_input_trig node', 'probe_trigger node')
    source += '''
let buffer = SF.sf_ref_load break_path;
let as_node = fn value: (Ptr) -> value;;
let node = chop buffer 0. 0. playback_rate step 0. |> as_node;
play_slice node 0 step 1.;
probe_render node;
play_slice node 4 (step / 4.) 0.7;
probe_render node;
'''
    script = temp / 'probe.ylc'
    script.write_text(source)
    output = run([str(ROOT / 'build/ylc'), '--base', str(ROOT), str(script)])
    assert output.count('Audible chop rendered') == 2, output
    print('Break playback and retrigger passed')
