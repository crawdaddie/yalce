#include "engine/sf_buffer.h"
#include <assert.h>
#include <math.h>
#include <stddef.h>

const SfBufferView *sf_ref_view(void *buffer) {
  (void)buffer;
  return NULL;
}

#include "libs/audio_jit/osc_kernels.c"

int main(void) {
  const double resonances[] = {0., 0.7};
  for (int setting = 0; setting < 2; setting++) {
    ScreamState state = {0};
    double previous = 0.;

    for (int i = 0; i < 4096; i++) {
      double input = i == 0 ? 1. : 0.;
      double output = ylc_audio_scream_filter_kernel(
          &state, 1. / 48000., 0.65, 0.45, resonances[setting], 0.75,
          input);
      assert(isfinite(output));
      assert(fabs(output) <= 1.01);
      assert(fabs(output - previous) < 1.01);
      previous = output;
    }
  }

  return 0;
}
