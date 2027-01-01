"""Nested stereo synths retain channel lanes during arithmetic and filtering."""
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
HELPER = r'''
#include "libs/engine/engine_core.h"
#include <assert.h>
#include <math.h>

int stereo_init(void) {
  init_ctx();
  get_audio_ctx()->sample_rate = 48000;
  get_audio_ctx()->spf = 1. / 48000;
  return 0;
}

int stereo_check(NodeRef node, double left, double right) {
  const int frames = 32;
  assert(node && node->block_perform && node->frame_perform);
  node->frame_perform = NULL;
  NodeRef buffer = render_to_buf(frames, node);
  assert(buffer && buffer->output.layout == 2);
  for (int i = 0; i < frames; i++) {
    assert(fabs(buffer->output.buf[2 * i] - left) < 1e-12);
    assert(fabs(buffer->output.buf[2 * i + 1] - right) < 1e-12);
  }
  return 0;
}
'''
with tempfile.TemporaryDirectory(prefix='ylc-stereo-') as tmp:
    tmp = Path(tmp)
    (tmp / 'helper.c').write_text(HELPER)
    library = tmp / 'helper.so'
    subprocess.run([
        'cc', '-shared', '-fPIC', '-I', str(ROOT), str(tmp / 'helper.c'),
        '-L', str(ROOT / 'libs/engine/build'), '-lyalce_synth',
        f'-Wl,-rpath,{ROOT / "libs/engine/build"}', '-o', str(library),
    ], check=True)
    source = tmp / 'test.ylc'
    source.write_text(f'''
open test/fixtures/audio_jit/DSP_noinit;
let _ = dlopen "{library}";
let stereo_init = extern fn () -> Int;
let stereo_check = extern fn Ptr -> Double -> Double -> Int;
stereo_init ();
let PairProbe = module () ->
  let stereo_inner = @Audio fn () -> ~[1., 2.];;
  let stereo_outer = @Audio fn () -> stereo_inner () * (~[3., 5.]);;
;
let stereo_pair = @Audio fn x -> ~[x, x * 2.];;
let stereo_rates = @Audio fn () -> stereo_pair (~[3., 5.]);;
let stereo_broadcast = @Audio fn () -> PairProbe.stereo_outer () * 2.;;
let stereo_filtered = @Audio fn () -> PairProbe.stereo_outer () |> dl_allpass 0.001 0.01 0.;;
type Stereo = Double;
let stereo_scale = @Audio fn gain input: (Stereo) -> input * gain;;
let stereo_input = @Audio fn () -> stereo_scale 2. (PairProbe.stereo_outer ());;
let stereo_mono = @Audio fn () -> stereo_scale 2. 3.;;
let stereo_partial = @Audio fn () ->
  let scale = stereo_scale 2.;
  scale (PairProbe.stereo_outer ())
;;
let curve = [| -1., 0.5, 1. |];
let shaped = @Audio fn x -> shaper curve ((~[-1., 1.]) * x);;
stereo_check (shaped 0.5) -0.25 0.75;
stereo_check (shaped 2.) -1. 1.;
let first_wave = [| -1., 0., 1. |];
let last_wave = [| 0., 1., 0. |];
let bank = table_bank [| first_wave, last_wave |];
let scan_curve = @Audio fn pos -> shaper_sweep bank 2. pos (~[-0.5, 2.]);;
stereo_check (scan_curve -1.) -0.5 1.;
stereo_check (scan_curve 0.25) -0.25 0.75;
stereo_check (scan_curve 2.) 0.5 0.;
let scan_pos = @Audio fn () -> shaper_sweep bank 2. (~[0., 0.5]) 0.;;
stereo_check (scan_pos ()) 0. 0.5;
let invalid_bank = @Audio fn () -> shaper_sweep bank 4. 0. (~[0., 1.]);;
stereo_check (invalid_bank ()) 0. 0.;
let triple = table_bank [| first_wave, last_wave, first_wave |];
let scan_three = @Audio fn () -> shaper_sweep triple 3. (~[0.5, 0.75]) 0.;;
stereo_check (scan_three ()) 1. 0.5;
let bad = table_bank [| first_wave, [| 1. |] |];
let uneven = @Audio fn () -> wavetable_osc bad 2. 0. (~[100., 200.]);;
stereo_check (uneven ()) 0. 0.;
# Both directions cross the wrap between the last and first samples.
let scan_wave = @Audio fn () ->
  let hz = ~[6000., -6000.];
  let pos = phasor 1500.;
  let phase = phasor hz;
  let reference = (1. - pos) * tabread first_wave phase + pos * tabread last_wave phase;
  wavetable_osc bank 2. pos hz - reference
;;
stereo_check (scan_wave ()) 0. 0.;
let weights = [| 0.5, 0.25, -0.25 |];
let harmonic = @Audio fn x -> cheby weights ((~[-1., 1.]) * x);;
stereo_check (harmonic 0.5) -0.625 0.375;
stereo_check (harmonic 2.) 0. 0.5;
let soft = Curve.soft 3.;
let hard = Curve.hard 4.;
let asym = Curve.asymmetric 0. 1.;
let folded = Curve.sine 3.;
let linear = Curve.hard 1.;
let rippled = Curve.ripple 17. 0.25 linear;
let ripple_pair = @Audio fn x -> ~[shaper linear x, shaper rippled x];;
stereo_check (ripple_pair 0.5) 0.5 0.625;
stereo_check (ripple_pair -0.5) -0.5 -0.625;
stereo_check (ripple_pair 0.) 0. 0.;
let clips = @Audio fn () -> ~[shaper soft -1., shaper hard 0.5];;
let folds = @Audio fn () -> ~[shaper asym -0.5, shaper folded 1.];;
stereo_check (clips ()) -1. 1.;
stereo_check (folds ()) 0. -1.;
stereo_check (PairProbe.stereo_outer ()) 3. 10.;
stereo_check (stereo_rates ()) 3. 10.;
stereo_check (stereo_broadcast ()) 6. 20.;
stereo_check (stereo_filtered ()) 0. 0.;
stereo_check (stereo_input ()) 6. 20.;
stereo_check (stereo_mono ()) 6. 6.;
stereo_check (stereo_partial ()) 6. 20.;
stereo_check (stereo_scale 2. (PairProbe.stereo_outer ())) 6. 20.;
stereo_check (stereo_scale 2. 3.) 6. 6.;
''')
    for level in ('-O0', '-O3'):
        result = subprocess.run([
            ROOT / 'build/ylc', level, '--dump-ir', '--verify-ir', '--base', ROOT, source,
        ], cwd=ROOT, text=True, capture_output=True, timeout=60)
        assert result.returncode == 0, result.stdout + result.stderr
        assert 'call double @ylc_read_inlet_node_lane_i32(' not in result.stderr, level
        # A standalone synth should only JIT the DSP it uses.
        assert '@ylc_audio_pitchshift_kernel(' not in result.stderr, level
    print('Nested stereo channel arithmetic, broadcast, and filtering passed')
