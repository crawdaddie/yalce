"""Step the score and check the stereo feedback tail without an audio device."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
patch = (root / "examples/nathan_ho/drones.ylc").read_text()
score = patch.split("# Playback")[0].replace("open libs/audio_jit/DSP;", """
open test/fixtures/audio_jit/DSP_noinit;
let notes = [|0|];
let (~>) = fn node: (Ptr) bus: (Ptr) -> notes[0] := notes[0] + 1; node;;
""")
score += r'''
let measure = fn events: (Coroutine of Double) time n ->
  match events () with
  | Some gap -> measure events (time + gap) (n + 1)
  | None -> print `chords={n} notes={notes[0]} seconds={time} ratio={note -16 / note 0}\n`
;;
measure (score (Ptr 0) 0) 0. 0;
let impulse = @Audio fn () -> reverb 5. (trig 0. * ~[1.,0.]);;
'''

with tempfile.TemporaryDirectory() as directory:
    path = Path(directory) / "drones.ylc"
    probe = path.with_suffix(".so")
    subprocess.run(["cc", "-shared", "-fPIC", "-I.", "-x", "c", "-", "-o", probe],
                   cwd=root, check=True, text=True, input=r"""
#include "libs/engine/node.h"
#include <assert.h>
#include <math.h>

void check_voice(Node *node) {
  Node *inputs[MAX_INPUTS] = {0};
  for (int i = 0; i < node->num_inputs; i++) {
    inputs[i] = (Node *)node->connections[i].source_node_index;
  }
  const int rate = 48000;
  double energy[2] = {0};
  assert(node->output.layout == 2);
  for (int i = 0; i < 6 * rate; i++) {
    int frame = i % node->output.size;
    node->frame_perform(node, node->state_ptr, inputs, frame, 1. / rate);
    for (int ch = 0; ch < 2; ch++) {
      double sample = node->output.buf[2 * frame + ch];
      assert(isfinite(sample) && fabs(sample) < 1.);
      if (i > rate) {
        energy[ch] += sample * sample;
      }
    }
  }
  assert(energy[0] > 1e-8 && energy[1] > 1e-8 && node->trig_end);
}
""")
    path.write_text(score + f'''
let _ = dlopen "{probe}";
let check_voice = extern fn Ptr -> ();
check_voice (impulse ());
check_voice (pad (note -16) 4. 0.3 1.);
''')
    output = subprocess.check_output(
        ["./build/ylc", "--verify-ir", "--base", str(root), str(path)],
        cwd=root, text=True, timeout=30,
    )
    assert "chords=24 notes=72 seconds=200.000000 ratio=0.400000" in output, output
