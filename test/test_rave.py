"""Run with a cached RAVE export. The optional live check opens the audio device."""
from pathlib import Path
import subprocess
import sys
import tempfile

root = Path(__file__).resolve().parents[1]
model = Path(sys.argv[1]).resolve(strict=True)
with tempfile.TemporaryDirectory() as directory:
    tmp = Path(directory)
    source = tmp / 'probe.ylc'
    probe = f'''
import libs/rave/Rave;
let model = Rave.load "{model}";
let probe = @Audio fn id -> Rave.fx id 0.1 0.1 0.5 0.5 (sin_osc 220. * 0.1);;
'''
    def run():
        subprocess.run([root/'build/ylc', '--base', root, '--verify-ir', source],
                       stdin=subprocess.DEVNULL, check=True, timeout=30, cwd=root)

    if '--live' in sys.argv:
        source.write_text('open libs/audio_jit/DSP;\n' + probe + '''
let n = probe model |> play_node;
let usleep = extern fn Int -> Int;
usleep 500000;
''')
        run()

    helper = tmp / 'check.c'
    helper.write_text(r'''
#include "libs/engine/engine_core.h"
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <unistd.h>

void probe_init(void) {
  init_ctx();
  get_audio_ctx()->sample_rate = 48000;
  get_audio_ctx()->spf = 1. / 48000;
}

void probe_check(Node *node) {
  assert(node && node->block_perform && node->output.layout == 2);
  Node *inputs[MAX_INPUTS] = {};
  for (int i = 0; i < node->num_inputs; i++) {
    inputs[i] = (Node *)node->connections[i].source_node_index;
  }
  double energy[2] = {};
  int active = 0, gaps = 0;
  for (int b = 0; b < 400; b++) {
    node->block_perform(node, node_state(node), inputs, 0, BUF_SIZE, 1./48000);
    double peak = 0;
    for (int i = 0; i < BUF_SIZE * 2; i++) {
      double value = node->output.buf[i];
      assert(isfinite(value));
      peak = fmax(peak, fabs(value));
      energy[i % 2] += value * value;
    }
    if (active && !peak) { gaps++; }
    active += peak > 0;
    usleep(5333);
  }
  fprintf(stderr, "Stereo energy %g %g, active blocks %d/400 gaps %d\n", energy[0],energy[1],active,gaps);
  assert(energy[0] > 0 && energy[1] > 0);
}
''')
    lib = tmp / 'check.so'
    subprocess.run(['cc', '-shared', '-fPIC', '-I',root,helper,'-o',lib,
                    '-Llibs/engine/build','-lyalce_synth','-lm',
                    f'-Wl,-rpath,{root / "libs/engine/build"}'],check=True,cwd=root)
    source.write_text(f'''
open test/fixtures/audio_jit/DSP_noinit;
let _ = dlopen "{lib}";
let probe_init = extern fn () -> ();
let probe_check = extern fn Ptr -> ();
probe_init ();
''' + probe + 'probe_check (probe model);\n')
    run()
