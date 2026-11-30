#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
python3 - <<'PY'
from pathlib import Path
import subprocess
import tempfile

source = Path('fm_hmm_midi.ylc').read_text()
status = source.split('let midi_status =', 1)[1].split('# DN2:', 1)[0]
handlers = source.split('let check_device =', 1)[1].split('# Start,', 1)[0]
stub = '''
open std/Opt;
let MIDI = module () ->
  let get_tl_tick = fn () -> 0;;
  let send_midi_start_ts = fn destination tick -> destination;;
;
'''
tests = '''
let is_some = fn option ->
  match option with | Some value -> true | None -> false
;;
let test = module () ->
  let test_status_ok = fn () -> is_some (midi_status "" 0);;
  let test_status_error = fn () -> is_some (midi_status "" (-1)) == false;;
  let test_missing_device = fn () ->
    is_some (Some 0 >>= check_device >>= check_tempo >>= start_midi) == false
  ;;
  let test_start_error = fn () -> is_some (start_midi (-1)) == false;;
  let test_chain = fn () ->
    is_some (Some 1 >>= check_device >>= check_tempo >>= start_midi) == EXPECTED
  ;;
;
'''
# Exercise the example's handlers without opening audio or MIDI devices.
for bpm, expected in [(120, 'true'), (0, 'false')]:
    with tempfile.NamedTemporaryFile(mode='w', suffix='.ylc') as script:
        script.write(stub + f'let bpm = {bpm}.;\nlet midi_status =' + status
                     + 'let check_device =' + handlers
                     + tests.replace('EXPECTED', expected))
        script.flush()
        result = subprocess.run(['build/ylc', '--test', script.name],
                                capture_output=True, text=True, timeout=30)
        assert result.returncode == 0 and '5 / 5 passed' in result.stdout, (
            result.stdout + result.stderr)
print('MIDI option handlers passed')
PY
