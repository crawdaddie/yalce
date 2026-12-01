"""Exercise the Launchpad mute grid without audio or MIDI hardware."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
script_source = (root / "gnarly_bass_kicks.ylc").read_text()
task_pad = "let task_pad =" + script_source.split("let task_pad =", 1)[1].split(";;", 1)[0] + ";;\n"
# Preserve the real Task type and module boundary; integer stubs missed this bug.
with tempfile.NamedTemporaryFile(mode="w", suffix=".ylc") as script:
    script.write("""open test/fixtures/audio_jit/DSP_noinit;
import Launchpad;
let muted_flag = fn task: (Task) -> if task_is_muted task then true else false;;
let beat = fn () -> yield 1.;;
let task_pad = fn task ->
  (fn () ->
    if task_is_muted task then (unmute_task task; true)
    else (mute_task task; false)
  )
;;
let connect_grid = fn () ->
  let task = beat () |> play_pattern 0.;
  Launchpad.setup [|task_pad task|]
;;
print "task-grid-types-ok\\n";
""")
    script.flush()
    result = subprocess.run(
        [root / "build/ylc", script.name], cwd=root,
        capture_output=True, text=True, timeout=30,
    )
assert result.returncode == 0 and "task-grid-types-ok" in result.stdout, (
    result.stdout + result.stderr
)

# Bare pointers and closure records must not be mixed without an adapter.
with tempfile.NamedTemporaryFile(mode="w", suffix=".ylc") as script:
    script.write("""open test/fixtures/audio_jit/DSP_noinit;
import Launchpad;
let invalid_grid = fn () -> Launchpad.setup [|(fn () -> true)|];;
""")
    script.flush()
    result = subprocess.run(
        [root / "build/ylc", script.name], cwd=root,
        capture_output=True, text=True, timeout=30,
    )
assert result.returncode != 0 and "Type Error" in result.stderr, (
    result.stdout + result.stderr
)

source = (root / "Launchpad.ylc").read_text()
grid = "\n".join(line for line in source.splitlines() if not (
    line.startswith(("import ", "open ")) or " = extern fn Ptr ->" in line
))
grid += "\n" + task_pad + "\nsetup [|task_pad kick_snare_task, task_pad hihat_task|];\n"
stub = '''
let char_of_int = extern fn Int -> Char;
let states = [|0, 0|];
let leds = [|char_of_int 0, char_of_int 0, char_of_int 0|];
let kick_snare_task = 0;
let hihat_task = 1;
let mute_task = fn task -> states[task] := 1; ();;
let unmute_task = fn task -> states[task] := 0; ();;
let task_is_muted = fn task -> states[task] != 0;;
let MIDI = module () ->
  let connect_input = fn name -> 0;;
  let midi_open = fn name -> 1;;
  let register_note_on_handler = fn channel callback -> ();;
  let send_note_on = fn destination channel note color ->
    if note == char_of_int 0 then (leds[0] := color; ())
    else if note == char_of_int 1 then (leds[1] := color; ())
    else if note == char_of_int 16 then (leds[2] := color; ())
    else ();
    0
  ;;
;
let reset = fn () -> states[0] := 0; states[1] := 0; ();;
'''
tests = '''
let test = module () ->
  let test_initial_lights = fn () -> leds[0] == pad_green && leds[1] == pad_green && leds[2] == pad_off;;
  let test_kick_toggle = fn () ->
    reset ();
    press_pad 0 1.;
    let muted = states[0] == 1 && states[1] == 0 && leds[0] == pad_red;
    press_pad 0 1.;
    muted && states[0] == 0 && leds[0] == pad_green
  ;;
  let test_hihat_toggle = fn () ->
    reset ();
    press_pad 1 1.;
    states[0] == 0 && states[1] == 1 && leds[1] == pad_red
  ;;
  let test_ignore_release = fn () ->
    reset ();
    press_pad 0 0.;
    states[0] == 0
  ;;
  let test_oversized_grid = fn () ->
    setup (array_fill_const (grid_width * grid_width + 1) (task_pad kick_snare_task));
    array_size (callbacks[0]) == 2
  ;;
  let test_empty_grid = fn () ->
    setup [| |];
    let cleared = leds[0] == pad_off && leds[1] == pad_off;
    setup [|task_pad kick_snare_task, task_pad hihat_task|];
    cleared
  ;;
  let test_captured_local = fn () ->
    let make_pad = fn () ->
      let count = [|0|];
      (fn () -> count[0] := count[0] + 1; count[0] % 2 == 0)
    ;;
    setup [|make_pad ()|];
    press_pad 0 1.;
    let first = leds[0] == pad_red;
    press_pad 0 1.;
    let second = leds[0] == pad_green;
    setup [|task_pad kick_snare_task, task_pad hihat_task|];
    first && second
  ;;
  let test_plain_callback = fn () ->
    setup [|callback (fn () -> false)|];
    press_pad 0 1.;
    let red = leds[0] == pad_red;
    setup [|task_pad kick_snare_task, task_pad hihat_task|];
    red
  ;;
  let test_mixed_environments = fn () ->
    reset ();
    let count = [|0|];
    setup [|task_pad kick_snare_task, (fn () -> count[0] := count[0] + 1; false)|];
    press_pad 0 1.;
    press_pad 1 1.;
    let correct = states[0] == 1 && count[0] == 1 && leds[1] == pad_red;
    setup [|task_pad kick_snare_task, task_pad hihat_task|];
    correct
  ;;
  let test_ignore_other_pads = fn () ->
    reset ();
    press_pad (-1) 1.;
    press_pad 2 1.;
    press_pad 8 1.;
    press_pad 16 1.;
    states[0] == 0 && states[1] == 0
  ;;
;
'''
with tempfile.NamedTemporaryFile(mode="w", suffix=".ylc") as script:
    script.write(stub + grid + tests)
    script.flush()
    result = subprocess.run(
        [root / "build/ylc", "--test", script.name], cwd=root,
        capture_output=True, text=True, timeout=30,
    )
assert result.returncode == 0 and "10 / 10 passed" in result.stdout, (
    result.stdout + result.stderr
)
print("Launchpad task grid passed")
