"""Check voice routing, MIDI ownership and calibration gating without hardware."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = (root / "fm_hmm_dn2.ylc").read_text()
source = source.rstrip().rstrip(";") + ";\n"
if source.endswith("\nstart ();\n"):
    source = source.removesuffix("start ();\n") + '''
match start () with | Ok _ -> () | Error message -> print message;
'''
source = source.replace("open libs/audio_jit/DSP;",
                        "open test/fixtures/audio_jit/DSP_noinit;")
source = source.replace("import libs/overwitch/DN2;", '''
let DN2 = module () ->
  let track0 = Ptr 10;
  let track1 = Ptr 11;
  let digitone_midi = 77;
  let wait = fn () -> "running";;
  let latency_samples = fn () -> 480;;
;
''')
source = source.replace("import libs/engine/bindings/MIDI;", '''
let MIDI = module () ->
  let midi_note = fn device channel note velocity gate ->
    print `NOTE {device} {channel} {gate}\\n`; 0
  ;;
  let midi_panic = fn device channel -> print `PANIC {device} {channel}\\n`; 0;;
;
let probe_route = extern fn Ptr -> Ptr -> Ptr;
let (~>) = fn source target -> probe_route source target;;
let set_audio_offset = fn samples -> print `OFFSET {samples}\\n`; 0;;
let schedule = fn quant pattern -> print "PATTERN\\n"; Ptr 0;;
let cancel_task = fn task -> print "CANCEL\\n";;
''')
source = source.replace("|> play_pattern 0.", "|> schedule 0.")

with tempfile.TemporaryDirectory() as directory:
    directory = Path(directory)
    helper = directory / "probe.c"
    library = directory / "probe.so"
    helper.write_text('''
#include "libs/engine/node.h"
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
void *probe(Node *node) {
  assert(node && node->output.layout == 2);
  return node;
}
void *probe_route(void *source, Node *target) {
  assert(target && target->output.layout == 2);
  assert((uintptr_t)source == 10 || (uintptr_t)source == 11);
  puts((uintptr_t)source == 10 ? "ACID_RETURN" : "PIANO_RETURN");
  return source;
}
''')
    subprocess.run(["cc", "-shared", "-fPIC", "-I.", str(helper),
                    "-o", str(library)], cwd=root, check=True)
    source = source.replace("type Stereo = Double;",
        f'let _ = dlopen "{library}";\nlet probe = extern fn Ptr -> Ptr;\n'
        'type Stereo = Double;').replace("|> play_node", "|> probe")
    cases = [(source, None),
             (source.replace("fn () -> 480;;", "fn () -> -1;;"), "calibration failed"),
             (source.replace("let digitone_midi = 77;", "let digitone_midi = 0;"),
              "MIDI unavailable"),
             (source.replace('fn () -> "running";;', 'fn () -> "failed";;'),
              "capture unavailable"),
             (source.replace('print `OFFSET {samples}\\n`; 0',
                             'print `OFFSET {samples}\\n`; -1'), "Invalid audio offset")]
    for case, error in cases:
        case += '''
let calls = [| 0 |];
let next = fn value: (Int) -> calls[0] := calls[0] + 1; Ok (value + 1);;
let label = fn value -> if value > 0 then Ok "positive" else Error "negative";;
match Ok 1 >>= label with
| Ok text -> if text == "positive" then print "BIND_GENERIC\\n" else ()
| Error _ -> ()
;
match Ok 2 >>= next with
| Ok value -> if value == 3 then print "BIND_VALUE\\n" else ()
| Error message -> ()
;
match Error "first" >>= next with
| Error message -> if message == "first" && calls[0] == 1 then print "BIND_STOP\\n" else ()
| Ok value -> ()
;
'''
        if error is None:
            case += '''
let phrase = x 0.5 60. 1;
phrase ();
phrase ();
stop ();
'''
        script = directory / "voices.ylc"
        script.write_text(case)
        result = subprocess.run(["build/ylc", "--verify-ir", str(script)],
                                cwd=root, capture_output=True, text=True, timeout=30)
        output = result.stdout + result.stderr
        assert result.returncode == 0, output
        assert "ACID_RETURN" in output and "PIANO_RETURN" in output, output
        assert "BIND_VALUE" in output and "BIND_STOP" in output, output
        assert "BIND_GENERIC" in output, output
        if error:
            assert error in output and "PATTERN" not in output, output
            if error != "Invalid audio offset":
                assert "OFFSET " not in output, output
            continue
        for expected in ["OFFSET 480", "PATTERN", "NOTE 77 0 0.250000",
                         "NOTE 77 1 0.050000", "PANIC 77 0", "PANIC 77 1"]:
            assert expected in output, output
print("DN2 HMM stereo routing, two MIDI voices and calibration gating passed")
