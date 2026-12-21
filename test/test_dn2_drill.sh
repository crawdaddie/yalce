#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
python3 - <<'PY'
from pathlib import Path
import subprocess
import tempfile

source = Path('dn2_drill.ylc').read_text()
for track in [0, 1, 2, 5]:
    assert f'DN2.track{track} ~> track{track};' in source
source = source.replace('open libs/audio_jit/DSP;',
                        'open test/fixtures/audio_jit/DSP_noinit;')
dn2 = 'let DN2 = module () ->\n' + ''.join(
    f'let track{i} = Ptr 0;\n' for i in range(16)) + 'let digitone_midi = 1; let wait = fn () -> "running";; ;'
source = source.replace('import libs/overwitch/DN2;', dn2)
routes = source.split('let digitone =', 1)[0]
with tempfile.TemporaryDirectory() as directory:
    directory = Path(directory)
    helper = directory / 'nodes.c'
    library = directory / 'nodes.so'
    helper.write_text('''
#include "libs/engine/node.h"
#include <assert.h>
#include <stdio.h>
void *probe_node(Node *node) {
  assert(node && node->output.layout == 2);
  puts("NODE");
  return node;
}
''')
    subprocess.run(['cc', '-shared', '-fPIC', '-I.', str(helper),
                    '-o', str(library)], check=True)
    routes = routes.replace('import libs/engine/bindings/MIDI;',
        f'let _ = dlopen "{library}";\nlet probe_node = extern fn Ptr -> Ptr;\n'
        'let (~>) = fn source target -> source;;')
    routes = routes.replace('|> play_node', '|> probe_node')
    script = directory / 'routes.ylc'
    script.write_text(routes + '\nprint "routing_ready\\n";\n')
    result = subprocess.run(['build/ylc', '--verify-ir', str(script)],
                            capture_output=True, text=True, timeout=60)
assert result.returncode == 0 and result.stdout.count('NODE\n') == 4, (
    result.stdout + result.stderr)
start = source.index('let track0 = strip')
end = source.index('let digitone =', start)
source = source[:start] + source[end:]
stub = '''
let MIDI = module () ->
  let midi_open = fn name -> 1;;
  let get_tl_tick = fn () -> 0;;
  let send_midi_start_ts = fn destination tick -> print `START {tick}\\n`; 0;;
  let send_midi_clock_ts = fn destination tick -> print `CLOCK {tick}\\n`; 0;;
  let send_midi_stop = fn destination -> print "STOP\\n"; 0;;
  let midi_panic = fn destination channel -> print `PANIC {channel}\\n`; 0;;
  let midi_note = fn destination channel pitch velocity duration ->
    print `NOTE {channel} {pitch} {velocity} {duration}\\n`;
    if destination == 1 && (channel == 0 || channel == 1 || channel == 2 || channel == 5)
      && pitch >= 0. && pitch <= 127. && velocity > 0 && velocity <= 127
      && duration > 0. then 0 else -1
  ;;
;
let schedule = fn quant pattern -> print "PATTERN\\n"; Ptr 0;;
'''
source = source.replace('import libs/engine/bindings/MIDI;', stub)
source = source.replace('|> play_pattern 0.', '|> schedule 0.')
source = source.split('# stop () cancels', 1)[0]
tests = '''
let valid_row = fn row index ->
  if index >= array_size row then weight_sum row 0 0 > 0
  else row[index] >= 0 && valid_row row (index + 1)
;;
let valid_matrix = fn matrix width index ->
  if index >= array_size matrix then true
  else array_size (matrix[index]) == width && valid_row (matrix[index]) 0
    && valid_matrix matrix width (index + 1)
;;
let valid_events = fn events index ->
  if index >= array_size events then true else (
    let (beats, mask, velocity) = events[index];
    let straight = beats * 16.;
    beats > 0. && straight == (Math.floor straight)
      && mask >= 0 && mask < 4
      && (if mask == 0 then velocity == 0 else velocity >= 7 && velocity <= 121)
      && valid_events events (index + 1)
  )
;;
let valid_phrases = fn index ->
  if index >= array_size phrases then true
  else array_size (phrases[index]) > 0 && valid_events (phrases[index]) 0
    && valid_phrases (index + 1)
;;
let phrase_length = fn events index ->
  if index >= array_size events then 0. else (
    let (beats, _, _) = events[index];
    beats + phrase_length events (index + 1)
  )
;;
let slow_roll = fn events spacing index ->
  if index >= array_size events then true else (
    let (beats, _, _) = events[index];
    beats >= spacing && slow_roll events spacing (index + 1)
  )
;;
let test = module () ->
  let test_matrices = fn () ->
    array_size transitions == array_size emissions
      && valid_matrix transitions (array_size transitions) 0
      && valid_matrix emissions (array_size phrases) 0
  ;;
  let test_phrases = fn () -> valid_phrases 0;;
  let test_jungle_backbone = fn () ->
    let events = phrases[0];
    let (_, offbeat, _) = events[3];
    let (_, backbeat, _) = events[4];
    let (_, ghost, velocity) = events[6];
    offbeat == kick && backbeat == snare && ghost == snare && velocity < 60
  ;;
  let test_slower_rolls = fn () ->
    slow_roll (phrases[3]) 0.125 0 && slow_roll (phrases[4]) 0.25 0
      && slow_roll (phrases[6]) 0.25 0 && slow_roll (phrases[12]) 0.125 0
      && slow_roll (phrases[15]) 0.125 0 && slow_roll (phrases[17]) 0.125 0
  ;;
  let test_lengths = fn () ->
    phrase_length (phrases[0]) 0 == 4.
      && phrase_length (phrases[11]) 0 == 0.5
      && phrase_length (phrases[19]) 0 == 8.
      && phrase_length (phrases[3]) 0 == 1.
      && phrase_length (phrases[4]) 0 == 1.
      && phrase_length (phrases[6]) 0 == 1.5
      && phrase_length (phrases[12]) 0 == 1.
      && phrase_length (phrases[15]) 0 == 1.
      && phrase_length (phrases[17]) 0 == 0.75
  ;;
  let test_advance = fn () ->
    let (state, phrase, index) = advance (0, 0, 0);
    state == 0 && phrase == 0 && index == 1
  ;;
  let test_zero_weights = fn () ->
    let row = [|0, 2, 0, 3|];
    pick_weight row 0 0 == 1 && pick_weight row 0 1 == 1
      && pick_weight row 0 2 == 3 && pick_weight row 0 4 == 3
  ;;
  let test_long_stream = fn () ->
    let valid = [|true|];
    let pattern = hmm (0, 0, 0);
    for i = 0 .. 4096 in (
      match pattern () with
      | Some (beats, mask, velocity) ->
        if beats <= 0. || mask < 0 || mask >= 4 then (valid[0] := false; ()) else ()
      | None -> (valid[0] := false; ())
    );
    valid[0]
  ;;
  let test_rest = fn () ->
    print "REST_BEGIN\\n";
    let duration = dispatch (4., rest, 0);
    print "REST_END\\n";
    duration == 4. * beat
  ;;
  let test_hmm = fn () ->
    let pattern = hmm (0, 10, 0);
    match pattern () with
    | Some (beats, mask, velocity) -> beats == 4. && mask == rest && velocity == 0
    | None -> false
  ;;
  let test_all_drums = fn () ->
    for i = 0 .. 32 in (fire 3 0 100 0.02);
    true
  ;;
  let test_hat_pattern = fn () ->
    let pattern = hats 0;
    let valid = [|true|];
    for i = 0 .. 16 in (
      match pattern () with
      | Some wait -> if wait == beat / 4. then () else (valid[0] := false; ())
      | None -> (valid[0] := false; ())
    );
    valid[0]
  ;;
  let test_stop_tracks = fn () -> stop (); true;;
  let test_transport = fn () ->
    let pattern = run ();
    let timing = clock ();
    pattern () == Some 0. && timing () == Some clock_interval
  ;;
  let test_tempo = fn () -> bpm == 160. && beat == 0.375 && clock_interval == 0.015625;;
;
'''
with tempfile.NamedTemporaryFile(mode='w', suffix='.ylc') as script:
    script.write(source + tests)
    script.flush()
    result = subprocess.run(['build/ylc', '--verify-ir', '--test', script.name],
                            capture_output=True, text=True, timeout=60)
output = result.stdout + result.stderr
assert result.returncode == 0 and '15 / 15 passed' in output, output
assert 'NOTE ' not in output.split('REST_BEGIN\n')[1].split('REST_END\n')[0], output
notes = [line.split() for line in output.splitlines() if line.startswith('NOTE ')]
channels = [int(note[1]) for note in notes]
assert set(channels) == {0, 1, 2, 5}, output
assert channels.count(1) == 32 and channels.count(5) == 16, output
assert channels.count(0) + channels.count(2) == 32, output
hats = [note for note in notes if int(note[1]) == 5]
assert len({note[3] for note in hats}) > 1, output
assert len({note[4] for note in hats}) > 1, output
panics = [int(line.split()[1]) for line in output.splitlines() if line.startswith('PANIC ')]
assert panics == [0, 1, 2, 5], output
assert output.index('START 0\n') < output.index('CLOCK 0\n'), output
assert output.count('PATTERN\n') == 3, output
assert 'submission failed' not in output, output
print('DN2 drill: kick/snare/hat, slower rolls, phrases, rests and transport passed')
PY
