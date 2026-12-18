#include <assert.h>
#include <math.h>

// Count expensive coefficient calculations without instrumenting the renderer.
static int warps, tunings;
#define tan(x) (warps++, tan(x))
#define cos(x) (tunings++, cos(x))
#include "libs/audio_jit/osc_kernels.c"
#undef tan
#undef cos

int main(void) {
  OttState ott = {0}, lr = {0};
  DisperserState disp = {0};
  const double spf = 1. / 48000.;
  const double next_spf = 1. / 44100.;
  double low, mid, high;

  for (int i = 0; i < 256; i++) {
    double x = sin(i * 0.1);
    ott_split(&ott, spf, 120., 2500., x, &low, &mid, &high);
    ylc_audio_lr_comp_kernel(&lr, spf, -10., 2., 0.3, 0.7, x);
    ylc_audio_disperser_kernel(&disp, spf, 120., 0.4, 0.5, x);
  }
  assert(warps == 4 && tunings == 1);

  ott_split(&ott, spf, 180., 2500., 0., &low, &mid, &high);
  assert(warps == 5 && low == 0. && mid == 0. && high == 0.);
  ott_split(&ott, spf, 180., 3000., 1., &low, &mid, &high);
  assert(warps == 6);
  ott_split(&ott, next_spf, 180., 3000., 1., &low, &mid, &high);
  assert(warps == 8);

  ylc_audio_disperser_kernel(&disp, spf, 120., 0.6, 0.5, 1.);
  assert(tunings == 1);
  ylc_audio_disperser_kernel(&disp, spf, 180., 0.6, 0.5, 1.);
  ylc_audio_disperser_kernel(&disp, spf, 180., 0.6, 0.25, 1.);
  ylc_audio_disperser_kernel(&disp, next_spf, 180., 0.6, 0.25, 1.);
  assert(tunings == 4);
}
