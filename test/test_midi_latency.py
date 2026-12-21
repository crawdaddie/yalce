import importlib.util
from pathlib import Path
import subprocess
import tempfile
import unittest

import numpy as np
from scipy.io import wavfile

spec = importlib.util.spec_from_file_location(
    "midi_latency", Path(__file__).resolve().parents[1] / "tools/midi_latency.py")
latency = importlib.util.module_from_spec(spec)
spec.loader.exec_module(latency)


class LatencyTest(unittest.TestCase):
    def recording(self, offsets):
        rate = 48000
        audio = np.zeros(((len(offsets) + 2) * rate, 2), dtype=np.float32)
        for index, offset in enumerate(offsets):
            sample = (index + 1) * rate
            audio[sample:sample + 20, 0] = 0.25
            audio[sample + offset:sample + offset + 100, 1] = 0.5
        return rate, audio

    def test_offsets(self):
        offsets = [480, 484, 476, -100]
        rate, audio = self.recording(offsets)
        np.testing.assert_array_equal(latency.measure(rate, audio, expected=4), offsets)

    def test_pcm(self):
        rate, audio = self.recording([480])
        for dtype, scale, midpoint in [(np.int16, 32768, 0), (np.uint8, 128, 128)]:
            pcm = (audio * scale + midpoint).astype(dtype)
            self.assertEqual(latency.measure(rate, pcm, expected=1)[0], 480)

    def test_missing_return(self):
        rate, audio = self.recording([480])
        audio[:, 1] = 0
        with self.assertRaisesRegex(ValueError, "No clear hardware onset"):
            latency.measure(rate, audio, expected=1)

    def test_partial_capture(self):
        rate, audio = self.recording([480, 484, 476, 480])
        audio[4 * rate:, 1] = 0
        offsets = latency.measure(rate, audio, expected=4)
        np.testing.assert_array_equal(offsets[:3], [480, 484, 476])
        self.assertTrue(np.isnan(offsets[3]))

        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "partial.wav"
            wavfile.write(path, rate, audio)
            result = subprocess.run(["python3", spec.origin, str(path),
                                     "--expected", "4"],
                                    capture_output=True, text=True)
        self.assertEqual(result.returncode, 1)
        self.assertIn("3/4 hardware hits detected", result.stdout)
        self.assertIn("Missing hardware hits: 4", result.stdout)
        self.assertIn("Median offset: 480 samples", result.stdout)
        self.assertIn("Mean offset: 480 samples", result.stdout)
        self.assertIn("Incomplete capture", result.stdout)

    def test_wav_command(self):
        rate, audio = self.recording([480, 484, 476, 480])
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "capture.wav"
            wavfile.write(path, rate, audio)
            result = subprocess.run(["python3", spec.origin, str(path),
                                     "--expected", "4"],
                                    capture_output=True, text=True, check=True)
        self.assertIn("Median offset: 480 samples (10.000 ms)", result.stdout)
        self.assertIn("Mean offset: 480 samples (10.000 ms)", result.stdout)
        self.assertIn("Maximum absolute residual: 4 samples", result.stdout)

    def test_invalid_capture(self):
        rate, audio = self.recording([480])
        with self.assertRaisesRegex(ValueError, "Expected 32"):
            latency.measure(rate, audio)
        audio[0, 0] = 1
        with self.assertRaisesRegex(ValueError, "clips"):
            latency.measure(rate, audio, expected=1)

    def test_capture_script(self):
        root = Path(__file__).resolve().parents[1]
        source = (root / "dn2_latency.ylc").read_text()
        source = source.replace("open libs/audio_jit/DSP;",
                                "open test/fixtures/audio_jit/DSP_noinit;")
        source = source.replace("import libs/overwitch/DN2;", '''
let DN2 = module () ->
  let track2 = Ptr 0;
  let digitone_midi = 1;
  let latency_samples = fn () -> 480;;
  let wait = fn () -> "running";;
;
''')
        source = source.replace("import libs/engine/bindings/MIDI;", '''
let MIDI = module () ->
  let midi_note = fn device channel note velocity gate ->
    print `NOTE {channel} {note} {velocity} {gate}\\n`; 0
  ;;
  let midi_panic = fn device channel -> print `PANIC {device} {channel}\\n`; 0;;
;
let record_start = fn name seconds -> print `RECORD {seconds}\\n`; 1;;
let record_stop = fn () -> print "RECORD_STOP\\n";;
let set_audio_offset = fn samples -> print `OFFSET {samples}\\n`; 0;;
let schedule = fn quant pattern -> Ptr 0;;
let cancel_task = fn task -> ();;
let (~>) = fn source target -> source;;
''')
        source = source.replace("|> play_pattern 0.", "|> schedule 0.")
        source += '''
print `EXPECTED_OFFSET {compensation_samples}\\n`;
let calibration = run ();
for index = 0 .. (hit_count + 4) in (calibration (); ());
stop ();
'''
        with tempfile.TemporaryDirectory() as directory:
            directory = Path(directory)
            helper = directory / "probe.c"
            library = directory / "probe.so"
            helper.write_text('''
#include "libs/engine/node.h"
#include <assert.h>
#include <stdio.h>
void *probe(Node *node) {
  assert(node && node->output.layout == 2);
  puts("STEREO");
  return node;
}
''')
            subprocess.run(["cc", "-shared", "-fPIC", "-I.", str(helper),
                            "-o", str(library)], cwd=root, check=True)
            source = source.replace("type Stereo = Double;",
                f'let _ = dlopen "{library}";\n'
                'let probe = extern fn Ptr -> Ptr;\ntype Stereo = Double;')
            source = source.replace("|> play_node", "|> probe")
            script = directory / "capture.ylc"
            script.write_text(source)
            result = subprocess.run(["build/ylc", "--verify-ir", str(script)],
                cwd=root, capture_output=True, text=True, timeout=60)
            failed_source = source.split('print `EXPECTED_OFFSET', 1)[0]
            failed_source = failed_source.replace(
                "let latency_samples = fn () -> 480;;",
                "let latency_samples = fn () -> -1;;")
            script.write_text(failed_source)
            failed = subprocess.run(["build/ylc", "--verify-ir", str(script)],
                cwd=root, capture_output=True, text=True, timeout=60)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertEqual(result.stdout.count("NOTE 2 60.000000 100 0.050000"), 32,
                         result.stdout)
        self.assertEqual(result.stdout.count("STEREO\n"), 33)
        self.assertEqual(result.stdout.count("RECORD_STOP\n"), 2)
        self.assertEqual(result.stdout.count("PANIC 1 2\n"), 1)
        expected = next(line for line in result.stdout.splitlines()
                        if line.startswith("EXPECTED_OFFSET "))
        self.assertEqual(result.stdout.splitlines().count(
            expected.removeprefix("EXPECTED_")), 1)
        self.assertIn("Capture complete:", result.stdout)
        self.assertEqual(failed.returncode, 0, failed.stdout + failed.stderr)
        self.assertIn("DN2 MIDI latency calibration failed", failed.stdout)
        self.assertNotIn("RECORD ", failed.stdout)
        self.assertNotIn("OFFSET ", failed.stdout)


if __name__ == "__main__":
    unittest.main()
