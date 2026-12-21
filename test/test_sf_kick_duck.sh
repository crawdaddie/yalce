#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."

python3 - <<'PY'
from array import array
from pathlib import Path
import re
import subprocess
import tempfile

SAMPLE_RATE = 48000
RECOVERY = 0.8
SECONDS = 3
TOLERANCE = 1e-9

# Render the patch's envelope without its sample file or audio device.
patch = Path('sf_kick_test.ylc').read_text()
envelope = re.search(r'let env = (.*?);', patch).group(1)
with tempfile.TemporaryDirectory() as directory:
    directory = Path(directory)
    helper = directory / 'render.c'
    library = directory / 'render.so'
    helper.write_text('''
#include "libs/engine/ctx.h"
#include "libs/engine/engine_core.h"
#include "lang/runtime/ylc_stdlib.h"
#include <assert.h>
#include <stdio.h>

int render_probe(Node *node, _String path) {
  const int sample_rate = 48000;
  const int frames = sample_rate * 3;
  init_ctx();
  ctx.sample_rate = sample_rate;
  ctx.spf = 1.0 / sample_rate;
  Node *buffer = render_to_buf(frames, node);
  assert(buffer && buffer->output.layout == 1);
  FILE *file = fopen(path.chars + path.offset, "wb");
  assert(file);
  assert(fwrite(buffer->output.buf, sizeof(double), frames, file) == frames);
  assert(fclose(file) == 0);
  return 0;
}
''')
    subprocess.run(['cc', '-shared', '-fPIC', '-I.', str(helper),
                    '-Llibs/engine/build', '-lyalce_synth',
                    '-Wl,-rpath,' + str(Path('libs/engine/build').resolve()),
                    '-o', str(library)], check=True)
    source = f'''open test/fixtures/audio_jit/DSP_noinit;
import std/Math;
let _ = dlopen "{library}";
let render_probe = extern fn Ptr -> String -> Int;
'''
    for frequency in (1, 4):
        source += f'''let probe_{frequency} = @Audio fn () ->
  let tr = trig {frequency}.;
  {envelope}
;;
render_probe (probe_{frequency} ()) "{directory / str(frequency)}";
'''
    script = directory / 'duck.ylc'
    script.write_text(source)
    result = subprocess.run(['./build/ylc', '--verify-ir', '--base',
                             str(Path.cwd()), str(script)],
                            text=True, capture_output=True, timeout=30)
    assert result.returncode == 0, result.stdout + result.stderr
    for frequency in (1, 4):
        samples = array('d')
        samples.frombytes((directory / str(frequency)).read_bytes())
        period = SAMPLE_RATE // frequency
        for frame in range(period, SAMPLE_RATE * SECONDS, period):
            # Allow one sample of oscillator rounding at each trigger.
            assert min(samples[frame - 1:frame + 2]) < TOLERANCE, (
                'duck did not reset', frequency, frame, samples[frame])
            expected = min((period - 1) / SAMPLE_RATE / RECOVERY, 1.)
            assert abs(samples[frame - 2] - expected) < 3 / SAMPLE_RATE / RECOVERY
        assert all(-TOLERANCE <= value <= 1. + TOLERANCE for value in samples)

print('Kick duck resets on overlapping triggers and recovers to unity')
PY
