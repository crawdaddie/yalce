"""Step Nathan Ho scores without an audio device."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]


def check(name, cases):
    patch = root / "examples/nathan_ho" / name / f"{name}.ylc"
    code = patch.read_text().split("# Playback")[0].replace("open libs/audio_jit/DSP;", """
open test/fixtures/audio_jit/DSP_noinit;
let (~>) = fn node: (Ptr) bus: (Ptr) -> node;;
let play_node = fn node: (Ptr) -> node;;
let set_input_trig = fn bus: (Ptr) i: (Int) -> bus;;
let set_input_scalar = fn bus: (Ptr) i: (Int) x: (Double) -> bus;;
""").replace("play_node", "mock_play").replace("set_input_", "mock_input_")
    code += r'''
let elapsed = fn events: (Coroutine of Double) time ->
  match events () with
  | Some dt -> elapsed events (time + dt)
  | None -> print `beats={time / beat}\n`
;;
let bus = Ptr 0;
''' + "".join(f"elapsed ({start}) 0.;\n" for start, _ in cases)
    with tempfile.TemporaryDirectory() as directory:
        path = Path(directory) / "score.ylc"
        path.write_text(code)
        output = subprocess.check_output(
            ["./build/ylc", "--verify-ir", "--base", str(root), str(path)],
            cwd=root, text=True, timeout=30,
        )
        actual = [float(line[6:]) for line in output.splitlines() if line.startswith("beats=")]
        assert actual == [beats for _, beats in cases], output


check("glitch", [("score bus", 91)])
check("dnb", [(f"bar bus {lane} {pattern} 0 0", 4)
              for lane in range(6) for pattern in range(8)])
check("acid", [(f"breaks bus {row} 0", 6) for row in range(28)] + [
    ("melody bus 0", 48), ("subLine 0", 48), ("pads bus 0", 144), ("transitions ()", 96),
])
check("cinematic", [
    ("phrase bus 0. beat 0.02 11 0", 11),
    ("phrase bus 1. beat 0.015 4 0", 4),
    ("phrase bus 0. (beat * 3.) 0.03 4 0", 12),
    ("clankPhrase bus 22 0", 22),
    ("arpeggio bus", round((7 * 0.07 + 3) / 0.21, 6)),
])
check("glitchy_ambient", [
    ("mainline bus bus", 35),
    # 29 beats of lead-in plus 401 intervals from the source envelope.
    ("movingGrains bus", 70.824034),
])
# Every rotation preserves the Golomb row's prefix durations.
check("interrupted_drones", [("intro bus", round(31 + 1 / 3, 6))] + [
    (f"phrase bus (Phrase (5. * beat) {i} {5-i} {i} {n}) 0 0", total / 5)
    for i in range(6)
    for n, total in enumerate([1, 4, 10, 18, 23, 25], 1)
])
