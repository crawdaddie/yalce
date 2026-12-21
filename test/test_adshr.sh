#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."

python3 - <<'PY'
from pathlib import Path
import subprocess
import tempfile

with tempfile.TemporaryDirectory() as directory:
    directory = Path(directory)
    source = directory / 'adshr.c'
    binary = directory / 'adshr'
    source.write_text(r'''
#include "libs/engine/sf_buffer.h"
#include <stddef.h>
#include "libs/audio_jit/osc_kernels.c"
#include <assert.h>
#include <math.h>

static void check(double actual, double expected) {
  assert(fabs(actual - expected) < 1e-9);
}

static void check_decay(void) {
  DecayState state = {0};
  check(ylc_audio_decay_kernel(&state, 0.1, 1., 1.), 1.);
  check(ylc_audio_decay_kernel(&state, 0.1, 1., 0.), exp(-0.1));
  check(ylc_audio_decay_kernel(&state, 0.1, 2., 0.), exp(-0.2));
  check(ylc_audio_decay_kernel(&state, 0.2, 2., 0.), exp(-0.25));
  check(ylc_audio_decay_kernel(&state, 0.2, 0., 0.), exp(-0.35));
  check(ylc_audio_decay_kernel(&state, 0.2, 1., 0.), 0.);
}

int main(void) {
  check_decay();
  AdshrState state = {0};
  double values[9];
  for (int i = 0; i < 9; i++) {
    values[i] = ylc_audio_adshr_kernel(&state, 0.1, 0.2, 0.2, 0.5, 0.2,
                                       0.2, 0., 0., 0., 1.);
  }
  double expected[] = {0., 0.5, 1., 0.75, 0.5, 0.5, 0.5, 0.25, 0.};
  for (int i = 0; i < 9; i++) {
    check(values[i], expected[i]);
  }

  state = (AdshrState){0};
  check(ylc_audio_adshr_kernel(&state, 0.1, 0.2, 0.2, 0.5, 0.2, 0.2,
                               1., 0., 0., 1.), 0.);
  check(ylc_audio_adshr_kernel(&state, 0.1, 0.2, 0.2, 0.5, 0.2, 0.2,
                               1., 0., 0., 1.) < 0.5, 1.);
  return 0;
}
''')
    subprocess.run(['cc', '-O2', '-w', '-I.', '-Iengine', '-Ilang', '-Ilang/runtime',
                    '-Ilibs/audio_jit',
                    str(source), '-lm', '-o', str(binary)],
                    check=True)
    subprocess.run([str(binary)], check=True)
    print('ADSHR regression passed')
PY
