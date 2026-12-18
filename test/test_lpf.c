#include "libs/audio_jit/osc_kernels.c"
#include <assert.h>

// Compare with the original Filter.lpf recurrence across parameter changes.
int main(void) {
  BiquadState state = {0};
  double x1 = 0., x2 = 0., y1 = 0., y2 = 0.;
  for (int i = 0; i < 2048; i++) {
    double spf = i < 1024 ? 1. / 48000. : 1. / 44100.;
    double freq = i < 512 ? 800. : 1400.;
    double q = i < 1536 ? 0.707 : 1. + 0.1 * sin(i);
    double x = sin(i * 0.1);
    double w = 2. * M_PI * freq * spf;
    double c = cos(w);
    double alpha = sin(w) / (2. * q);
    double a0 = 1. + alpha;
    double b0 = ((1. - c) / 2.) / a0;
    double y = b0 * x + ((1. - c) / a0) * x1 + b0 * x2 -
               (-2. * c / a0) * y1 - ((1. - alpha) / a0) * y2;
    assert(fabs(ylc_audio_lpf_kernel(&state, spf, freq, q, x) - y) < 1e-12);
    x2 = x1;
    x1 = x;
    y2 = y1;
    y1 = y;
  }
}
