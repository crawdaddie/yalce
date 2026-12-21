"""Render adam_1's stereo effects bus without audio hardware or its sequencers."""
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
HELPER = r'''
#include "libs/engine/engine_core.h"
#include <assert.h>
#include <math.h>

enum { TEST_RATE = 48000 };

int adam_init(void) {
  init_ctx();
  get_audio_ctx()->sample_rate = TEST_RATE;
  get_audio_ctx()->spf = 1. / TEST_RATE;
  return 0;
}

int adam_check(NodeRef node) {
  NodeRef output = render_to_buf(TEST_RATE, node);
  assert(output && output->output.layout == 2);
  double energy = 0.;
  double width = 0.;
  for (int i = 0; i < TEST_RATE; i++) {
    double left = output->output.buf[2 * i];
    double right = output->output.buf[2 * i + 1];
    assert(isfinite(left) && isfinite(right));
    energy += left * left + right * right;
    width += (left - right) * (left - right);
  }
  assert(energy > 1e-8 && width > 1e-8);
  return 0;
}
'''
with tempfile.TemporaryDirectory(prefix='ylc-adam-timezone-') as tmp:
    tmp = Path(tmp)
    (tmp / 'helper.c').write_text(HELPER)
    library = tmp / 'helper.so'
    subprocess.run([
        'cc', '-shared', '-fPIC', '-I', str(ROOT), str(tmp / 'helper.c'),
        '-L', str(ROOT / 'libs/engine/build'), '-lyalce_synth', '-lm',
        f'-Wl,-rpath,{ROOT / "libs/engine/build"}', '-o', str(library),
    ], check=True)
    (tmp / 'Timezone.ylc').write_text((ROOT / 'libs/audio_jit/Timezone.ylc').read_text().replace(
        'open DSP;', 'open test/fixtures/audio_jit/DSP_noinit;'))
    source = (ROOT / 'adam_1.ylc').read_text().split('let fx_node =')[0]
    source = source.replace('open libs/audio_jit/DSP;', 'open test/fixtures/audio_jit/DSP_noinit;').replace(
        'open libs/audio_jit/Timezone;', 'open Timezone;')
    source += f'''
let _ = dlopen "{library}";
let adam_init = extern fn () -> Int;
let adam_check = extern fn Ptr -> Int;
adam_init ();
let adam_stereo = @Audio fn () -> ~[sin_osc 440. * 0.05, sin_osc 660. * 0.1];;
adam_check (fx 5. 0. 1. 0.4 1. (adam_stereo ()));
'''
    path = tmp / 'test.ylc'
    path.write_text(source)
    result = subprocess.run([
        ROOT / 'build/ylc', '--verify-ir', '--base', ROOT, path,
    ], cwd=ROOT, text=True, capture_output=True, timeout=90)
    assert result.returncode == 0, (result.returncode, result.stdout + result.stderr)
    assert 'domain must be static' not in result.stderr, result.stderr
    print('adam_1 stereo Timezone send passed')
