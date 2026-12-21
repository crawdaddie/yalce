#!/usr/bin/env python3
"""Check two bars of paired audio/MIDI hits without hardware."""
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
source = (ROOT / 'snare_midi.ylc').read_text()
source = source.replace('open libs/audio_jit/DSP;', f'''
let _ = dlopen "{ROOT}/libs/audio_jit/libaudio_jit.so";
open libs/audio_jit/DSP_common;
let audio_hits = [|0|];
let midi_hits = [|0|];
let midi_ok = [|true|];
let play_node = fn node -> (audio_hits[0] := audio_hits[0] + 1; node);;
let cancel_task = fn handle -> ();;
''', 1)
source = source.replace('import libs/engine/bindings/MIDI;', '''
let MIDI = module () ->
  let midi_open = fn name -> 123;;
  let midi_note = fn port channel pitch velocity duration ->
    midi_ok[0] := midi_ok[0] && port == 123 && channel == 3
      && pitch == 60. && velocity == 100 && duration == 0.1
      && audio_hits[0] == midi_hits[0] + 1;
    midi_hits[0] := midi_hits[0] + 1;
    0
  ;;
;
''', 1)
source = source.replace('let performance = run () |> play_pattern 0.;',
                        'let performance = Ptr 0;')
source += '''
let pattern = run ();
let first = pattern () == Some beat && audio_hits[0] == 0;
let second = pattern () == Some (2. * beat) && audio_hits[0] == 1;
let fourth = pattern () == Some beat && audio_hits[0] == 2;
let next_bar = pattern () == Some beat && audio_hits[0] == 2;
let sixth = pattern () == Some (2. * beat) && audio_hits[0] == 3;
let eighth = pattern () == Some beat && audio_hits[0] == 4;
let passed = first && second && fourth && next_bar && sixth && eighth
  && midi_ok[0] && midi_hits[0] == 4;
print `paired backbeat: {passed}\\n`;
'''
with tempfile.TemporaryDirectory(prefix='ylc-snare-midi-') as directory:
    script = Path(directory) / 'check.ylc'
    script.write_text(source)
    result = subprocess.run([str(ROOT / 'build/ylc'), '--base', str(ROOT), str(script)],
                            cwd=ROOT, capture_output=True, text=True, timeout=30)
    output = result.stdout + result.stderr
    assert result.returncode == 0, output
    assert 'paired backbeat: true' in output.lower(), output
    print('Paired snare backbeat passed')
