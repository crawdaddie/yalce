#!/usr/bin/env python3
from pathlib import Path
import subprocess


ROOT = Path(__file__).resolve().parents[1]
prelude = """open test/fixtures/audio_jit/DSP_noinit;
let modulator = @Audio fn () -> sin_osc 2. * 100. + 200.;;
let voice = @Audio fn freq -> sin_osc freq * 0.1;;"""
block = """(
let modulation = modulator ();
voice modulation |> play_node
)"""

# Separate REPL inputs must retain the synth's constructor and DSP helpers.
chunks = [prelude, block, block, 'print "audio-repl-ok\\n";', "%quit"]
source = "".join(" \\\n".join(chunk.splitlines()) + "\n\n" for chunk in chunks)
result = subprocess.run(
    [ROOT / "build/ylc", "-i", "--base", str(ROOT)], input=source,
    cwd=ROOT, capture_output=True, text=True, timeout=30,
)
output = result.stdout + result.stderr
assert result.returncode == 0, output
assert "Error" not in output and "Symbols not found" not in output, output
assert "audio-repl-ok\n" in result.stdout, output
print("Audio synths survive separate REPL inputs")
