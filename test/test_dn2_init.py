"""MIDI must connect after Overwitch configures the USB device."""

from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = (root / "libs/overwitch/DN2.ylc").read_text()
midi = (root / "libs/midi/dn2_midi.ylc").read_text()
midi = "\n".join(line for line in midi.splitlines()
                 if not line.startswith(("let _ = dlopen", "import ")))
midi = midi.replace("extern fn Int -> Int;", "fn device -> 0;;")
midi = midi.replace("let begin_calibration = fn () -> dn2_cal_begin device;;",
                    "let begin_calibration = fn () -> phases[0] := 1; 0;;")
midi = midi.replace("let end_calibration = fn () -> dn2_cal_end device;;",
                    "let end_calibration = fn () -> phases[0] := 2; 0;;")
stub = '''
let connected = [| false |];
let calibrations = [| 0 |];
let phases = [| 0 |];
let MIDI = module () ->
  let midi_open = fn name -> connected[0] := true; 77;;
;
let Overwitch = module () ->
  let open_device = fn name -> connected[0] := false; Ptr 0;;
  let channels = fn device -> 42;;
  let stereo = fn device channel -> Ptr 0;;
  let close = fn device -> ();;
  let status = fn device -> "running";;
  let wait = fn device -> "running";;
  let level = fn device channel -> 0.;;
  let calibrate = fn device midi channel first width note ->
    if connected[0] && phases[0] == 1 && midi == 77 && channel == 15 && first == 32
      && width == 2 && note == 60. then (
        calibrations[0] := calibrations[0] + 1; 480
      ) else -1
  ;;
  let latency_samples = fn device -> -1;;
;
'''
source = source.replace("import libs/overwitch/Overwitch;", stub)
source = source.replace("import libs/midi/dn2_midi;",
                        "let dn2_midi = module () ->\n" + midi + "\n;\n")
source += '''
let check = fn () ->
  if connected[0] && digitone_midi == 77 && calibrations[0] == 1
    && phases[0] == 2 && latency_samples () == 480 then print "MIDI_READY\\n"
  else print "MIDI_DISCONNECTED\\n"
;;
check ();
'''
cases = [source,
         source.replace("+ 1; 480", "+ 1; -1")
               .replace("latency_samples () == 480", "latency_samples () == -1"),
         source.replace("phases[0] := 2; 0", "phases[0] := 2; -1")
               .replace("latency_samples () == 480", "latency_samples () == -1"),
         source.replace("phases[0] := 1; 0", "phases[0] := 1; -1")
               .replace("calibrations[0] == 1", "calibrations[0] == 0")
               .replace("phases[0] == 2", "phases[0] == 1")
               .replace("latency_samples () == 480", "latency_samples () == -1")]
for case in cases:
    with tempfile.TemporaryDirectory() as directory:
        script = Path(directory) / "init.ylc"
        script.write_text(case)
        result = subprocess.run(["build/ylc", "--verify-ir", str(script)],
                                cwd=root, capture_output=True, text=True, timeout=30)
    assert result.returncode == 0 and "MIDI_READY" in result.stdout, (
        result.stdout + result.stderr)
print("DN2 MIDI initialization, calibration ordering and failure cleanup passed")
