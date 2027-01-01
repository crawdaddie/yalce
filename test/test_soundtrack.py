"""Step both soundtrack loops without opening an audio device."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
patch = (root / "examples/nathan_ho/sountrack/soundtrack.ylc").read_text()
score = patch.split("# Playback")[0].replace("open libs/audio_jit/DSP;", """
open test/fixtures/audio_jit/DSP_noinit;
let sends = [|0|];
let (~>) = fn node: (Ptr) bus: (Ptr) -> sends[0] := sends[0] + 1; node;;
let set_input_scalar = fn bus: (Ptr) i: (Int) x: (Double) -> bus;;
let set_input_trig = fn bus: (Ptr) i: (Int) -> bus;;
""")
score = score.replace("set_input_", "mock_input_")
score = score.replace("let beep = @Audio", "let audioBeep = @Audio").replace(
    "# Score", """
let lastPan = [|0.75|];
let beep = fn freq dur pos ->
  if pos == lastPan[0] then print "repeated pan" else ();
  lastPan[0] := pos;
  Ptr 0
;;
""")
score += r'''
let measure = fn events: (Coroutine of Double) time count ->
  match events () with
  | Some gap -> measure events (time + gap) (count + 1)
  | None -> print `events={count} beats={time / beat} sends={sends[0]}\n`
;;
let bus = Ptr 0;
measure (cycle (Returns bus bus bus)) 0. 0;
sends[0] := 0;
measure (melody bus bus 0 0 0.25) 0. 0;
'''

with tempfile.TemporaryDirectory() as directory:
    path = Path(directory) / "score.ylc"
    path.write_text(score)
    output = subprocess.check_output(
        ["./build/ylc", "--verify-ir", "--base", str(root), str(path)],
        cwd=root, text=True, timeout=30,
    )
    assert "repeated pan" not in output, output
    assert "events=8 beats=100.000000 sends=12" in output, output
    assert "events=1140 beats=285.000000 sends=735" in output, output
