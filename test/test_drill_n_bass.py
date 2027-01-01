"""Check the duration of every drum production and both concurrent parts."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
patch = (root / "examples/nathan_ho/drill_n_bass/drill_n_bass.ylc").read_text()
score = patch.split("# Playback")[0].replace("open libs/audio_jit/DSP;", """
open test/fixtures/audio_jit/DSP_noinit;
let (~>) = fn node: (Ptr) bus: (Ptr) -> node;;
let set_input_trig = fn bus: (Ptr) i: (Int) -> bus;;
""")
score += r'''
let measure = fn events: (Coroutine of Double) time ->
  match events () with
  | Some gap -> measure events (time + gap)
  | None -> time / beat
;;
print `loaded={SF.sf_ref_valid drums && SF.sf_ref_valid drums2}\n`;
'''
cases = {
    "eighth 0": 0.5, "mirror 62. 0.25 1. 0.708": 0.5,
    "stutter 0. 4 0.125 1.": 0.5, "stutter 0. 8 0.0625 0.562": 0.5,
    **{f"fill 12 {i}": 1 for i in range(7)},
    **{f"halfFill 56 {i}": 2 for i in range(4)},
    **{f"bar 0 {i}": 4 for i in range(3)},
    "kit drums dry": 16, "kit drums processed": 16, "kit drums live": 32,
    "backing drums live 0": 32, "tones drums 0": 128, "breaks drums 0": 128,
}
for name in cases:
    score += f'print `{name}={{measure ({name}) 0.}}\\n`;\n'

with tempfile.TemporaryDirectory() as directory:
    path = Path(directory) / "score.ylc"
    path.write_text(score)
    output = subprocess.check_output(
        ["./build/ylc", "--verify-ir", "--base", str(root), str(path)],
        cwd=root, text=True, timeout=30,
    )
    assert "loaded=True" in output, output
    for name, beats in cases.items():
        assert f"{name}={beats:.6f}" in output, output
