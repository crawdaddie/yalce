#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
python3 - <<'PY'
from pathlib import Path
import subprocess
import tempfile

source = Path('examples/dn2_tracks.ylc').read_text()
notes = 'let digitone =' + source.split('let digitone =', 1)[1].split('let performance =', 1)[0]
if 'let Snare = module' in notes:
    start = notes.index('let Snare = module')
    end = notes.index('# The MIDI helper', start)
    notes = notes[:start] + notes[end:]
stub = '''
open test/fixtures/audio_jit/DSP_noinit;
import std/Math;
let DN2 = module () -> let digitone_midi = 1; let wait = fn () -> "STATE";; ;
let Snare = module () ->
  let play = fn params: (List of (String, Double)) -> ();;
;
let MIDI = module () ->
  let midi_open = fn name -> if name == "Elektron Digitone II MIDI 1" then 1 else 0;;
  let midi_note = fn destination channel note velocity gate ->
    if destination == 1 && (channel == 1 || channel == 2) && note >= 0. && note <= 127.
      && velocity == 100 && gate == 0.1 then 0 else -1
  ;;
;
'''
tests = '''
let positive_wait = fn value ->
  match value with | Some wait -> wait > 0. | None -> false
;;
let test = module () ->
  let test_channel_and_note = fn () -> hit () == 0;;
  let test_backbeat = fn () ->
    let pattern = run ();
    positive_wait (pattern ()) && positive_wait (pattern ())
      && positive_wait (pattern ()) && positive_wait (pattern ())
  ;;
;
'''
unavailable = '''
let test = module () ->
  let test_capture_unavailable = fn () ->
    capture_ready == false
  ;;
;
'''
for state in ['running', 'closed', 'failed']:
    checks = tests if state == 'running' else unavailable
    count = 2 if state == 'running' else 1
    with tempfile.NamedTemporaryFile(mode='w', suffix='.ylc') as script:
        script.write(stub.replace('STATE', state) + notes + checks)
        script.flush()
        result = subprocess.run(['build/ylc', '--test', script.name],
                                capture_output=True, text=True, timeout=30)
        assert result.returncode == 0 and f'{count} / {count} passed' in result.stdout, (
            result.stdout + result.stderr)
print('DN2 MIDI channel, pattern and readiness wait passed')
PY
