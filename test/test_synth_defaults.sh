#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."

python3 - <<'PY'
from pathlib import Path
import subprocess
import tempfile

with tempfile.TemporaryDirectory() as directory:
    directory = Path(directory)
    helper = directory / 'probe.c'
    library = directory / 'probe.so'
    helper.write_text('''
#include "libs/engine/ctx.h"
#include <assert.h>

int probe_update(Node *node, int index, double value) {
  audio_instructions_queue *queue = &get_audio_ctx()->msg_queue;
  assert(queue->num_msgs == 1);
  audio_instruction msg = pop_msg(queue);
  assert(msg.type == NODE_SET_SCALAR && msg.payload.NODE_SET_SCALAR.target == node);
  assert(msg.payload.NODE_SET_SCALAR.input == index && msg.payload.NODE_SET_SCALAR.value == value);
  return 1;
}

double probe_sample(Node *node) {
  const double sample_rate = 48000;
  assert(node && node->frame_perform);
  Node *inputs[MAX_INPUTS] = {0};
  for (int i = 0; i < node->num_inputs; i++) {
    inputs[i] = (Node *)node->connections[i].source_node_index;
  }
  node->frame_perform(node, node->state_ptr, inputs, 0, 1.0 / sample_rate);
  return node->output.buf[0];
}
''')
    subprocess.run(['cc', '-shared', '-fPIC', '-I.', str(helper),
                    '-o', str(library)], check=True)
    source = f'''
open test/fixtures/audio_jit/DSP_noinit;
open std/Dynamics;
open Patterns;
let _ = dlopen "{library}";
let probe_sample = extern fn Ptr -> Double;
let tone = @Audio fn freq dur -> freq + dur * 100.;;
let defaults = [|55., 4.|];
let make = synth_default defaults tone;
let original = make ([]);
let direct = tone 55. 4.;
let probe_update = extern fn Ptr -> Int -> Double -> Int;
let params = [("missing", Dynamic 3.), ("dur", Dynamic 2.), ("dur", Dynamic 9.),
              ("freq", Dynamic "skip"), ("freq", Dynamic 5.)];
set_input_plist original params;
probe_update original 1 2.;
set_input_plist direct [("freq", 11.), ("freq", 12.)];
probe_update direct 0 12.;
let freq_ref = Dynamic 39.;
let refs = [("freq", freq_ref), ("freq", Dynamic 99.)];
let first = make refs;
let updated = dynamic_set freq_ref 42.;
print `native={{probe_sample first == 439. && probe_sample (make refs) == 442.}}\\n`;
let samples = every [0.5,] |> bpm_ctx 120. |> pbind "freq" (every [39.,])
  |> cor_map (fn (ctx, _) -> ctx.plist |> make |> probe_sample);
let field = match samples () with | Some sample -> sample == 439. | None -> false;
print `field={{field}}\\n`;
print `dynamic={{probe_sample (make [("freq", Dynamic 39.), ("dur", Dynamic "skip"), ("dur", Dynamic 9.)]) == 439.}}\\n`;
print `empty={{probe_sample original == 455.}}\\n`;
print `override={{probe_sample (make [("freq", 39.), ("dur", 1.)]) == 139.}}\\n`;
print `reset={{probe_sample (make ([("freq", 46.)])) == 446.}}\\n`;
print `captured={{defaults[0] == 55. && defaults[1] == 4.}}\\n`;
print `duplicate={{probe_sample (make [("dur", 2.), ("dur", 3.)]) == 355.}}\\n`;
print `unknown={{probe_sample (make ([("missing", 9.)])) == 455.}}\\n`;
print `original={{probe_sample original == 455.}}\\n`;
print `empty_again={{probe_sample (make ([])) == 455.}}\\n`;
'''
    path = directory / 'defaults.ylc'
    path.write_text(source)
    result = subprocess.run(['./build/ylc', '--verify-ir', '--base',
                             str(Path.cwd()), str(path)],
                            text=True, capture_output=True, timeout=30)
    output = result.stdout + result.stderr
    assert result.returncode == 0, output
    for name in ('empty', 'override', 'reset', 'captured', 'duplicate',
                 'native', 'field', 'dynamic', 'unknown', 'original', 'empty_again'):
        assert f'{name}=True' in output, output
    print('Synth defaults regression passed')
PY
