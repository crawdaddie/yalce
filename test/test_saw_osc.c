#include "../libs/audio_jit/osc_kernels.c"
#include <assert.h>

int main(void) {
  SawOscState state = {0};
  double lo = 0., hi = 0., sum = 0.;
  // Visit every table entry and midpoint, including the wrap.
  const int frames = 2 * SAW_TABSIZE;
  for (int i = 0; i < frames; ++i) {
    double x = ylc_audio_saw_osc_kernel(&state, 1. / frames, 1.);
    assert(x >= -1. && x <= 1.);
    lo = fmin(lo, x);
    hi = fmax(hi, x);
    sum += x;
  }
  assert(lo < -0.999999 && hi > 0.999999);
  assert(fabs(sum / frames) < 1e-12);
}
