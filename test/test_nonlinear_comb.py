"""Render the nonlinear feedback circuit without audio hardware."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
helper = r'''
#include "libs/engine/engine_core.h"
#include <math.h>
#include <stdlib.h>

enum { TEST_RATE = 48000, TEST_FRAMES = TEST_RATE,
       SHORT_DELAY = TEST_RATE / 500, LONG_DELAY = TEST_RATE / 20 };
typedef enum { NO_FEEDBACK, POSITIVE, NEGATIVE, SILENT, MIN_DELAY, MAX_DELAY } Check;

void feedback_init(void) {
  init_ctx();
  Ctx *ctx = get_audio_ctx();
  ctx->sample_rate = TEST_RATE;
  ctx->spf = 1. / TEST_RATE;
}

bool feedback_check(NodeRef source, Check check) {
  NodeRef out = render_to_buf(TEST_FRAMES, source);
  if (!out || out->output.layout != 1) {
    return false;
  }
  double *samples = out->output.buf;
  bool good = true;
  double tail = 0.;
  for (int i = 0; i < TEST_FRAMES; i++) {
    good &= isfinite(samples[i]) && fabs(samples[i]) <= 1.;
    if (i > 0) {
      tail += fabs(samples[i]);
    }
  }
  if (check == SILENT) {
    good &= samples[0] == 0. && tail == 0.;
  } else {
    good &= fabs(samples[0] - tanh(2.)) < 1e-12;
    good &= check == NO_FEEDBACK ? tail == 0. : tail > 0.01;
    if (check == POSITIVE || check == NEGATIVE) {
      good &= check == POSITIVE ? samples[SHORT_DELAY] > 0. : samples[SHORT_DELAY] < 0.;
    }
  }
  if (check == MIN_DELAY) {
    good &= samples[1] > 0.;
  }
  if (check == MAX_DELAY) {
    for (int i = 1; i < LONG_DELAY; i++) {
      good &= samples[i] == 0.;
    }
    good &= samples[LONG_DELAY] > 0.;
  }
  return good;
}
'''
with tempfile.TemporaryDirectory(prefix="ylc-feedback-") as tmp:
    tmp = Path(tmp)
    (tmp / "helper.c").write_text(helper)
    library = tmp / "helper.so"
    subprocess.run([
        "cc", "-shared", "-fPIC", "-I", str(root), str(tmp / "helper.c"),
        "-L", str(root / "libs/engine/build"), "-lyalce_synth", "-lm",
        f"-Wl,-rpath,{root / 'libs/engine/build'}", "-o", str(library),
    ], check=True)
    script = tmp / "test.ylc"
    script.write_text(f'''
open test/fixtures/audio_jit/DSP_noinit;
let _ = dlopen "{library}";
let feedback_init = extern fn () -> ();
let feedback_check = extern fn Ptr -> Int -> Bool;
let _ = feedback_init ();
let impulse = @Audio fn time fb -> nonlinear_comb time fb 2. 6000. (trig 0.);;
let silence = @Audio fn () -> nonlinear_comb 0.002 3. 2. 6000. 0.;;
let test = module () ->
  let test_no_feedback = fn () -> feedback_check (impulse 0.002 0.) 0;;
  let test_positive = fn () -> feedback_check (impulse 0.002 0.9) 1;;
  let test_negative = fn () -> feedback_check (impulse 0.002 (-0.9)) 2;;
  let test_overdrive = fn () -> feedback_check (impulse 0.002 3.) 1;;
  let test_min_delay = fn () -> feedback_check (impulse (-1.) 0.9) 4;;
  let test_max_delay = fn () -> feedback_check (impulse 1. 0.9) 5;;
  let test_silence = fn () -> feedback_check (silence ()) 3;;
;
''')
    result = subprocess.run([
        root / "build/ylc", "--base", root, "--test", script,
    ], cwd=root, text=True, capture_output=True)
    print(result.stdout, end="")
    print(result.stderr, end="")
    assert result.returncode == 0, result.returncode
    assert "7 / 7 passed" in result.stdout
