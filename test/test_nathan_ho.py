"""Step the granular score without opening an audio device."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
patch = (root / "examples/nathan_ho/granular.ylc").read_text()
score = patch.split("# Playback")[0].replace("open libs/audio_jit/DSP;", """
open test/fixtures/audio_jit/DSP_noinit;
let (~>) = fn node: (Ptr) bus: (Ptr) -> node;;
let set_input_trig = fn bus: (Ptr) i: (Int) -> bus;;
""")
# Drive the concurrent bass part separately.
score = score.replace("wubs bassBus 0 0 |> play_pattern 0.;", "();")
score += r'''
let measure = fn events: (Coroutine of Double) count ->
  let elapsed = [|0.|];
  let n = [|0|];
  for i = 0 .. (count + 1) in (
    match events () with
    | Some gap -> (
      elapsed[0] := elapsed[0] + gap;
      n[0] := n[0] + 1;
      ()
    )
    | None -> ()
  );
  print `events={n[0]} seconds={elapsed[0]}\n`
;;
prepare ();
let buf = SF.load_ref "examples/nathan_ho/2026-12-24-source.wav";
measure (source ()) 8;
measure (direct buf buf) 7;
measure (wubs buf 0 0) 28;
measure (cloud buf buf 0) 3201;
'''

with tempfile.TemporaryDirectory() as directory:
    path = Path(directory) / "score.ylc"
    probe = path.with_suffix(".so")
    subprocess.run(["cc", "-shared", "-fPIC", "-I.", "-x", "c", "-", "-o", probe],
                   cwd=root, check=True, text=True, input=r"""
#include "libs/engine/node.h"
#include <assert.h>
#include <math.h>

void check_dc(Node *node) {
  Node *inputs[MAX_INPUTS] = {0};
  for (int i = 0; i < node->num_inputs; i++) {
    inputs[i] = (Node *)node->connections[i].source_node_index;
  }

  const int rate = 48000;
  double dc[2] = {0};
  assert(node->output.layout == 2);
  for (int i = 0; i < rate; i++) {
    int frame = i % node->output.size;
    node->frame_perform(node, node->state_ptr, inputs, frame, 1. / rate);
    for (int ch = 0; ch < 2; ch++) {
      dc[ch] += node->output.buf[2 * frame + ch] / rate;
    }
  }
  assert(fabs(dc[0]) < 0.001 && fabs(dc[1]) < 0.001);
}

void check_perc(Node *node, int attack) {
  Node *inputs[MAX_INPUTS] = {0};
  const double rate = 48000.;
  const int release = 4800;
  for (int i = 0; i <= attack + release + 1; i++) {
    int frame = i % node->output.size;
    node->frame_perform(node, node->state_ptr, inputs, frame, 1. / rate);
    double phase = i < attack ? (double)i / attack : (double)(i - attack) / release;
    double curve = expm1(-4. * phase) / expm1(-4.);
    double expected = i < attack ? curve : 1. - curve;
    assert(fabs(node->output.buf[frame] - expected) < 0.0001);
  }
  assert(node->trig_end);
}
""")
    path.write_text(score + f'''
let _ = dlopen "{probe}";
let check_perc = extern fn Ptr -> Int -> ();
let envelope = @Audio fn () -> strike 0.001 0.1 (trig 0.) |> kill_on_end;;
let transient = @Audio fn () -> fall 0.1 (trig 0.) |> kill_on_end;;
check_perc (envelope ()) 48;
check_perc (transient ()) 0;
let check_dc = extern fn Ptr -> ();
check_dc (kickVerb 3.);
check_dc (vowel 1.5);
check_dc (vowelEcho 3.);
''')
    output = subprocess.check_output(
        ["./build/ylc", "--verify-ir", "--base", str(root), str(path)],
        cwd=root, text=True, timeout=30,
    )
    for events, seconds in [(8, 4.4375), (7, 82.5), (28, 15.75), (3201, 75)]:
        assert f"events={events} seconds={seconds:.6f}" in output, output
