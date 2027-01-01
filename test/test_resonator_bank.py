"""Check resonator bank impulse responses without audio hardware."""
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]

HELPER = r'''
#include "libs/engine/engine_core.h"
#include <assert.h>
#include <math.h>
#include <stdio.h>

void bank_init(int rate) {
  init_ctx();
  get_audio_ctx()->sample_rate = rate;
  get_audio_ctx()->spf = 1. / rate;
}

void bank_reset(NodeRef node) {
  node->state_init(node->state_ptr);
}

static double impulse(int n, double freq, double ring, double spf) {
  if (n < 0) {
    return 0.;
  }
  const double decay_60_db = 0.001;
  double phase = 2. * M_PI * freq * spf;
  return pow(decay_60_db, n * spf / ring) * sin((n + 1) * phase) / sin(phase);
}

void check_bank(NodeRef node, int modes, int lanes) {
  int frames = ctx_sample_rate() / 4;
  NodeRef out = render_to_buf(frames, node);
  assert(out && out->output.layout == lanes);
  double spf = get_audio_ctx()->spf;
  const double freqs[] = {440., 715.};
  const double rings[] = {0.05, 0.2};

  for (int n = 0; n < frames; n++) {
    double expected = 0.;
    for (int i = 0; i < modes; i++) {
      expected += 0.5 * (impulse(n, freqs[i], rings[i], spf)
                         - impulse(n - 2, freqs[i], rings[i], spf));
    }
    double actual = out->output.buf[n * lanes];
    if (!(fabs(actual - expected) < 1e-9)) {
      fprintf(stderr, "%d Hz, %d modes, %d lanes, frame %d: %.12g != %.12g\n",
              ctx_sample_rate(), modes, lanes, n, actual, expected);
      assert(0);
    }
    if (lanes == 2) {
      assert(out->output.buf[n * lanes + 1] == 0.);
    }
  }
}
'''

with tempfile.TemporaryDirectory(prefix="ylc-resonator-bank-") as directory:
    temp = Path(directory)
    helper = temp / "helper.c"
    helper.write_text(HELPER)
    library = temp / "helper.so"
    subprocess.run([
        "cc", "-shared", "-fPIC", "-I", ROOT, helper,
        "-L", ROOT / "libs/engine/build", "-lyalce_synth", "-lm",
        f"-Wl,-rpath,{ROOT / 'libs/engine/build'}", "-o", library,
    ], check=True)
    script = temp / "bank.ylc"
    script.write_text(f'''
open test/fixtures/audio_jit/DSP_noinit;
let _ = dlopen "{library}";
let bank_init = extern fn Int -> ();
let bank_reset = extern fn Ptr -> ();
let check_bank = extern fn Ptr -> Int -> Int -> ();
let dual = @Audio fn f ->
  let freqs = [|0., 0.|];
  freqs[0] := f;
  freqs[1] := f + 275.;
  trig 0. |> Filter.resonator_bank freqs [|0.05, 0.2|]
;;
let stereo = @Audio fn () ->
  Filter.resonator_bank [|440., 715.|] [|0.05, 0.2|] (~[trig 0., 0.])
;;
let short_freqs = @Audio fn () ->
  Filter.resonator_bank [|440.|] [|0.05, 0.2|] (trig 0.)
;;
let short_rings = @Audio fn () ->
  Filter.resonator_bank [|440., 715.|] [|0.05|] (trig 0.)
;;
let invalid = @Audio fn () ->
  Filter.resonator_bank [|440., 715., -200., 50000.|] [|0.05, 0., 0.2, 0.2|] (trig 0.)
;;
let empty = @Audio fn () ->
  Filter.resonator_bank [| |] [|0.1|] (trig 0.)
;;
bank_init 44100;
check_bank (dual 440.) 2 1;
bank_init 48000;
check_bank (dual 440.) 2 1;
let voice = stereo ();
check_bank voice 2 2;
bank_reset voice;
check_bank voice 2 2;
check_bank (short_freqs ()) 1 1;
check_bank (short_rings ()) 1 1;
check_bank (invalid ()) 1 1;
check_bank (empty ()) 0 1;
''')
    result = subprocess.run([
        ROOT / "build/ylc", "--no-cache", "--verify-ir", "--base", ROOT, script,
    ], cwd=ROOT, text=True, capture_output=True, timeout=60)
    assert result.returncode == 0, result.stdout + result.stderr
    assert "audio_jit:" not in result.stderr, result.stderr
    print("Resonator bank impulse checks passed")
