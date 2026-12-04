#!/usr/bin/env python3
"""Snare accents, ghosts and rolls must retrigger one shared voice."""
from pathlib import Path
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
source = (ROOT / 'jungle_fills.ylc').read_text()
source = source.replace('open libs/audio_jit/DSP;', f'''
let _ = dlopen "{ROOT}/libs/audio_jit/libaudio_jit.so";
open libs/audio_jit/DSP_common;
let nodes = [|0|];
let triggers = [|0|];
let play_node = fn node -> (nodes[0] := nodes[0] + 1; node);;
let play_pattern = fn delay pattern -> Ptr 0;;
let set_input_scalar = fn node index value -> node;;
let set_input_trig = fn node index -> (triggers[0] := triggers[0] + 1; node);;
''', 1)
source = re.sub(r'let snare = @Audio fn ([^\n]+) ->.*?;;',
                r'let snare = fn \1 -> Ptr 0;;', source, flags=re.S)
source += '''
play_roll 0 0 185.;
play_roll 1 0 185.;
play_roll 2 0 185.;
print `snare nodes: {nodes[0]}, triggers: {triggers[0]}\\n`;
'''
with tempfile.TemporaryDirectory() as directory:
    script = Path(directory) / 'snare.ylc'
    script.write_text(source)
    result = subprocess.run([str(ROOT / 'build/ylc'), '--base', str(ROOT), str(script)],
                            capture_output=True, text=True, timeout=30)
    output = result.stdout + result.stderr
    assert result.returncode == 0, output
    assert 'snare nodes: 1, triggers: 3' in output, output
    print('Snare choke routing passed')
