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
