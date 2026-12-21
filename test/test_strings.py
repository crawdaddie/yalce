#!/usr/bin/env python3
"""Check the stereo string voice's attack, sustain and release offline."""
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]


def run(args):
    result = subprocess.run(args, cwd=ROOT, capture_output=True, text=True, timeout=60)
    output = result.stdout + result.stderr
    assert result.returncode == 0, output
    return output


with tempfile.TemporaryDirectory(prefix='ylc-strings-') as directory:
    temp = Path(directory)
    helper = temp / 'probe.c'
    helper.write_text(r'''
#include "libs/engine/node.h"
#include <assert.h>
#include <math.h>

void check_strings(Node *node, double hold, double release, double rate) {
  assert(node && node->frame_perform && node->output.layout == 2);
  Node *inputs[MAX_INPUTS] = {0};
  for (int i = 0; i < node->num_inputs; i++) {
    inputs[i] = (Node *)node->connections[i].source_node_index;
  }

  const int frames = (int)((hold + release + 0.02) * rate);
  const double tolerance = 0.000001;
  double energy = 0.0;
  double stereo = 0.0;
  double onset = 0.0;
  double sustain = 0.0;
  for (int i = 0; i < frames; i++) {
    int frame = i % node->output.size;
    double time = i / rate;
    node->frame_perform(node, node->state_ptr, inputs, frame, 1.0 / rate);
    for (int lane = 0; lane < node->output.layout; lane++) {
      double sample = node->output.buf[frame * node->output.layout + lane];
      assert(isfinite(sample) && fabs(sample) < 1.0);
      energy += sample * sample;
      if (time < 0.05) {
        onset += sample * sample;
      }
      if (time >= 0.8 && time < 0.85) {
        sustain += sample * sample;
      }
      if (time > hold + release + 0.01) {
        assert(fabs(sample) < tolerance);
      }
    }
    stereo += fabs(node->output.buf[frame * 2] - node->output.buf[frame * 2 + 1]);
    if (time < hold) {
      assert(!node->trig_end);
    }
  }
  assert(energy > tolerance && stereo > tolerance && node->trig_end);
  if (hold > 0.85) {
    assert(sustain > onset);
  }
}
''')
    library = temp / 'probe.so'
    run(['cc', '-shared', '-fPIC', '-I', str(ROOT), str(helper), '-lm', '-o', str(library)])
    source = (ROOT / 'strings.ylc').read_text().replace(
        'open libs/audio_jit/DSP;',
        f'let _ = dlopen "{ROOT}/libs/audio_jit/libaudio_jit.so";\n'
        'open libs/audio_jit/DSP_common;\n'
        'let played = [|0|];\n'
        'let play_node = fn node -> (played[0] := played[0] + 1; node);;', 1)
    script = temp / 'probe.ylc'
    script.write_text(source + f'''
let _ = dlopen "{library}";
let check_strings = extern fn Ptr -> Double -> Double -> Double -> ();
print `Chord voices: {{played[0]}}\\n`;
check_strings (Strings.node ([])) 3. 1.2 48000.;
check_strings (Strings.node ([("freq", 55.), ("dur", 1.)])) 1. 1.2 44100.;
check_strings (Strings.node ([("freq", 1760.), ("dur", 1.)])) 1. 1.2 48000.;
# Releasing during the attack must still finish cleanly.
check_strings (Strings.node ([("dur", 0.08)])) 0.08 1.2 48000.;
print "Strings render: passed\\n";
''')
    output = run([str(ROOT / 'build/ylc'), '--base', str(ROOT), str(script)])
    assert 'Strings render: passed' in output, output
    assert 'Chord voices: 4' in output, output
    assert 'Error' not in output and 'Failed' not in output, output
    print('Strings render: passed')
