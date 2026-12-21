"""Check the six pattern timelines without audio or MIDI hardware."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = (root / "adam_launchpad.ylc").read_text()
drums = source[source.index("let steps_per_beat ="):source.index("let b = bass")]
synths = source[source.index("let synth_change_steps ="):source.index("let synth_task =")]
stub = '''
let beat = 1.;
let now = [|0.|];
let counts = array_fill_const 8 0;
let times = array_fill 8 (fn _ -> array_fill_const 64 0.);
let fills = [|true|];
let record = fn kind ->
  let count = counts[kind];
  times[kind][count] := now[0];
  counts[kind] := count + 1;
  ()
;;
let Math = module () ->
  let chance = fn probability action -> if fills[0] then (action (); ()) else ();;
  let rrand = fn lo hi -> lo;;
  let array_choose = fn arr -> arr[0];;
;
let fx_node = 0;
let v = [|0, 1, 2, 3|];
let midi_freq = fn note -> note;;
let random_fx = fn () -> 0.;;
let (~>) = fn node target -> node;;
let trigger_fx = fn selection -> record 7;;
let play_kick = fn d -> record 0; d * beat;;
let play_rim = fn d -> record 1; d * beat;;
let play_rim2 = fn d -> record 1; d * beat;;
let rim = fn freq duration -> record 2; 0;;
let metal_snare = fn duration pitch -> record 3; 0;;
let metal_hat = fn duration -> record 4; 0;;
let play_glitch1 = fn d -> record 5; d * beat;;
let play_glitch3 = fn d -> record 5; d * beat;;
let set_input_scalar = fn node input value -> record 6; node;;
let walk = fn co: (Coroutine of Double) steps ->
  if steps == 0 then true
  else match co () with
  | Some delay -> (now[0] := now[0] + delay; walk co (steps - 1))
  | None -> false
;;
let reset = fn () ->
  now[0] := 0.;
  for i = 0 .. array_size counts in counts[i] := 0;
  ()
;;
'''
tests = '''
let test = module () ->
  let test_kick_timing = fn () ->
    reset ();
    fills[0] := true;
    let complete = walk (kick_line ()) phrase_steps;
    complete && now[0] == 8. && counts[0] == 5
      && times[0][0] == 0. && times[0][1] == 2.25
      && times[0][2] == 4.5 && times[0][3] == 5.25 && times[0][4] == 6.75
      && counts[1] == 0 && counts[4] == 0 && counts[7] == 0
  ;;
  let test_kick_without_fills = fn () ->
    reset ();
    fills[0] := false;
    walk (kick_line ()) phrase_steps && counts[0] == 3
      && times[0][1] == 2.25 && times[0][2] == 5.25
  ;;
  let test_snare_timing = fn () ->
    reset ();
    fills[0] := true;
    let complete = walk (snare_line ()) phrase_steps;
    complete && now[0] == 8. && counts[1] == 5 && counts[2] == 28 && counts[3] == 6
      && times[1][0] == 1. && times[1][1] == 1.5 && times[1][2] == 2.5
      && times[1][3] == 3. && times[1][4] == 5.5
      && times[3][0] == 1. && times[3][1] == 3. && times[3][2] == 5.
      && times[3][3] == 6. && times[3][4] == 6.75 && times[3][5] == 7.5
      && counts[0] == 0 && counts[4] == 0 && counts[7] == 0
  ;;
  let test_hat_loop = fn () ->
    reset ();
    walk (hihat_line ()) (2 * phrase_steps) && now[0] == 16. && counts[4] == 56
      && times[4][0] == 0. && times[4][27] == 6.75
      && times[4][28] == 8. && times[4][55] == 14.75
      && counts[0] == 0 && counts[1] == 0 && counts[7] == 0
  ;;
  let test_glitch_timing = fn () ->
    reset ();
    walk (glitch_line ()) (2 * phrase_steps) && now[0] == 16.
      && counts[5] == 8 && times[5][0] == 7. && times[5][3] == 7.75
      && times[5][4] == 15. && times[5][7] == 15.75
      && counts[6] == 0 && counts[0] == 0 && counts[4] == 0 && counts[7] == 0
  ;;
  let test_fx_timing = fn () ->
    reset ();
    walk (fx_line ()) phrase_steps && now[0] == 8. && counts[7] == 10
      && times[7][0] == 1. && times[7][1] == 3. && times[7][2] == 5.
      && times[7][3] == 6. && times[7][4] == 6.75 && times[7][5] == 7.
      && times[7][6] == 7.25 && times[7][7] == 7.5 && times[7][8] == 7.5
      && times[7][9] == 7.75 && counts[5] == 0 && counts[3] == 0
  ;;
  let test_synth_timing = fn () ->
    reset ();
    walk (synth_line v) (3 * synth_change_steps) && now[0] == 48.
      && counts[6] == 4 && times[6][0] == 0. && times[6][1] == 16.
      && times[6][2] == 32. && times[6][3] == 32.
      && counts[5] == 0
      && counts[0] == 0 && counts[1] == 0 && counts[4] == 0 && counts[7] == 0
  ;;
;
'''
with tempfile.NamedTemporaryFile(mode="w", suffix=".ylc") as script:
    script.write(stub + drums + synths + tests)
    script.flush()
    result = subprocess.run(
        [root / "build/ylc", "--test", script.name], cwd=root,
        capture_output=True, text=True, timeout=30,
    )
assert result.returncode == 0 and "7 / 7 passed" in result.stdout, (
    result.stdout + result.stderr
)
print("Adam Launchpad pattern timelines passed")

# Compile the complete arrangement, replacing only hardware-facing startup.
smoke = source.replace("open libs/audio_jit/DSP;", '''
open test/fixtures/audio_jit/DSP_noinit;
let play_into = fn target node -> Ptr 0;;
let (~>) = fn node target -> play_into target node;;
let set_input_scalar = extern fn Ptr -> Int -> Double -> Ptr;
let set_input_trig = extern fn Ptr -> Int -> Ptr;
''', 1)
launchpad = (root / "Launchpad.ylc").read_text().replace(
    "import libs/engine/bindings/MIDI;", ""
)
smoke = smoke.replace("import Launchpad;", '''
let MIDI = module () ->
  let connect_input = fn name -> -1;;
  let midi_open = fn name -> 0;;
  let register_note_on_handler = extern fn Int -> (Int -> Double -> ()) -> ();
  let send_note_on = extern fn Int -> Char -> Char -> Char -> Int;
;
let Launchpad = module () ->
''' + launchpad + "\n;\n", 1)
smoke += '\nprint "adam-launchpad-smoke-ok\\n";\n'
with tempfile.NamedTemporaryFile(mode="w", suffix=".ylc") as script:
    script.write(smoke)
    script.flush()
    result = subprocess.run(
        [root / "build/ylc", script.name], cwd=root,
        capture_output=True, text=True, timeout=30,
    )
assert result.returncode == 0 and "adam-launchpad-smoke-ok" in result.stdout, (
    result.stdout + result.stderr
)
print("Adam Launchpad arrangement compiled")
