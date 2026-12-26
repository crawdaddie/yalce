"""Check complex drums without opening an audio device."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
patch = (root / "examples/nathan_ho/complex_drums/complex_drums.ylc").read_text()
score = patch.split("# Playback")[0].replace("open libs/audio_jit/DSP;", """
open test/fixtures/audio_jit/DSP_noinit;
let (~>) = fn node: (Ptr) bus: (Ptr) -> node;;
let set_input_scalar = fn bus: (Ptr) i: (Int) x: (Double) -> bus;;
let set_input_trig = fn bus: (Ptr) i: (Int) -> bus;;
""")
score += patch[patch.index("let first = SF.load_ref"):patch.index("let tasks =")]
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
let b = Buses first first first first second source;
print `loaded={SF.sf_ref_valid first && SF.sf_ref_valid second && SF.sf_ref_valid source}\n`;
measure (cycle b) 167;
measure (cloud b 0) 10001;
'''

with tempfile.TemporaryDirectory() as directory:
    path = Path(directory) / "score.ylc"
    probe = path.with_suffix(".so")
    subprocess.run(["cc", "-shared", "-fPIC", "-I.", "-x", "c", "-", "-o", probe],
                   cwd=root, check=True, text=True, input=r"""
#include "libs/engine/node.h"
#include <assert.h>
#include <math.h>

void check_end(Node *node) {
  Node *inputs[MAX_INPUTS] = {0};
  for (int i = 0; i < node->num_inputs; i++) {
    inputs[i] = (Node *)node->connections[i].source_node_index;
  }
  for (int i = 0; i < 4800; i++) {
    int frame = i % node->output.size;
    node->frame_perform(node, node->state_ptr, inputs, frame, 1. / 48000.);
    assert(node->output.buf[2 * frame] == 0.);
  }
}

void check_voice(Node *node, int seconds) {
  Node *inputs[MAX_INPUTS] = {0};
  for (int i = 0; i < node->num_inputs; i++) {
    inputs[i] = (Node *)node->connections[i].source_node_index;
  }

  const int rate = 48000;
  double energy = 0., dc[2] = {0};
  assert(node->output.layout == 2);
  for (int i = 0; i < seconds * rate; i++) {
    int frame = i % node->output.size;
    node->frame_perform(node, node->state_ptr, inputs, frame, 1. / rate);
    for (int ch = 0; ch < 2; ch++) {
      double sample = node->output.buf[2 * frame + ch];
      assert(isfinite(sample) && fabs(sample) <= 1.);
      energy += sample * sample;
      dc[ch] += sample;
    }
  }
  assert(energy > 0.001 && node->trig_end);
  assert(fabs(dc[0]) + fabs(dc[1]) < seconds * rate * 0.002);
}
""")
    path.write_text(score + f'''
let _ = dlopen "{probe}";
let check_end = extern fn Ptr -> ();
check_end (grain first 0.75 1. 0.7 0.501);
let check_voice = extern fn Ptr -> Int -> ();
check_voice (bass 3.) 4;
check_voice (texture 30.) 31;
check_voice (texture2 27.) 28;
check_voice (kickVerb 2.25) 3;
check_voice (vocalBass 1.125) 2;
check_voice (laser 1.125) 2;
check_voice (grain first 0.75 0.4 0.7 0.501) 1;
check_voice (slice second 0.2 0.3 1.) 1;
check_voice (slice2 source 0.2 0.3 4.) 1;
''')
    output = subprocess.check_output(
        ["./build/ylc", "--verify-ir", "--base", str(root), str(path)],
        cwd=root, text=True, timeout=30,
    )
    assert "events=10002 seconds=349.782665" in output
    assert "loaded=True" in output
    assert "events=167 seconds=58.012500" in output
