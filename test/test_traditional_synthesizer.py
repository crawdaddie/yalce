"""Run the 82-bar score without an audio device."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
patch = root / "examples/nathan_ho/traditional_synthesizer/traditional_synthesizer.ylc"
score = patch.read_text().split("# Playback")[0].replace("open libs/audio_jit/DSP;", """
open test/fixtures/audio_jit/DSP_noinit;
let mock_play = fn node: (Ptr) -> node;;
let sends = [|0|];
let (~>) = fn node: (Ptr) bus: (Ptr) -> sends[0] := sends[0] + 1; node;;
let set_input_scalar = fn bus: (Ptr) i: (Int) x: (Double) -> bus;;
""").replace("play_node", "mock_play").replace("set_input_scalar", "mock_input_scalar")
# Force every nonzero hit so both maps can be counted exactly.
score = score.replace("Math.rand_double ()", "0.")
score += r'''
let bus = Ptr 0;
for step = 0 .. steps in (drums bus 0 step 1.);
print `map1={sends[0]}\n`;
sends[0] := 0;
for step = 0 .. steps in (drums bus 5 step 1.);
print `map2={sends[0]}\n`;
sends[0] := 0;
let measure = fn events: (Coroutine of Double) time count ->
  if count == steps then print `opening={sends[0]}\n` else ();
  if count == 8 * steps then print `intro={sends[0]}\n` else ();
  if count == 26 * steps then (sends[0] := 0; ()) else ();
  if count == 27 * steps then print `drop={sends[0]}\n` else ();
  match events () with
  | Some gap -> measure events (time + gap) (count + 1)
  | None -> print `steps={count} beats={time / beat}\n`
;;
measure (score (Buses bus bus) 0 0 0) 0. 0;
'''

with tempfile.TemporaryDirectory() as directory:
    path = Path(directory) / "score.ylc"
    path.write_text(score)
    output = subprocess.check_output(
        ["./build/ylc", "--verify-ir", "--base", str(root), str(path)],
        cwd=root, text=True, timeout=30,
    )
    assert "map1=75" in output and "map2=81" in output, output
    assert "drop=78" in output, output  # 75 hits and three melody notes
    assert "opening=3" in output, output
    assert "intro=32" in output, output
    assert "steps=2460 beats=615.000000" in output, output
