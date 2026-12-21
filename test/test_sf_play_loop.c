#include "libs/engine/sf_buffer.h"
#include <assert.h>
#include <math.h>

#include "libs/audio_jit/osc_kernels.c"

static void assert_sample(double actual, double expected) {
  assert(fabs(actual - expected) < 1e-12);
}

static double play(BufplayState *state, SfBufferView *view, double rate,
                   double start, double loop_start, double loop_duration,
                   double trigger) {
  const double spf = 1. / 8.;

  return sf_play_loop_kernel(state, spf, view, rate, start, loop_start,
                             loop_duration, trigger, SF_PLAY_MIX);
}

static void test_forward_loop(void) {
  const double samples[] = {0., 1., 2., 3., 4., 5., 6., 7.};
  SfBufferView view = {samples, 8, 1, 8};
  BufplayState state = {0};

  assert_sample(play(&state, &view, 1., 0.25, 0.25, 0.5, 1.), 2.);
  assert_sample(play(&state, &view, 1., 0.25, 0.25, 0.5, 0.), 3.);
  assert_sample(play(&state, &view, 1., 0.25, 0.25, 0.5, 0.), 4.);
  assert_sample(play(&state, &view, 1., 0.25, 0.25, 0.5, 0.), 5.);
  assert_sample(play(&state, &view, 1., 0.25, 0.25, 0.5, 0.), 2.);
}

static void test_reverse_loop(void) {
  const double samples[] = {0., 1., 2., 3., 4., 5., 6., 7.};
  SfBufferView view = {samples, 8, 1, 8};
  BufplayState state = {0};

  assert_sample(play(&state, &view, -1., 0.625, 0.25, 0.5, 1.), 5.);
  assert_sample(play(&state, &view, -1., 0.625, 0.25, 0.5, 0.), 4.);
  assert_sample(play(&state, &view, -1., 0.625, 0.25, 0.5, 0.), 3.);
  assert_sample(play(&state, &view, -1., 0.625, 0.25, 0.5, 0.), 2.);
  assert_sample(play(&state, &view, -1., 0.625, 0.25, 0.5, 0.), 5.);
}

static void test_points_are_clamped(void) {
  const double samples[] = {0., 1., 2., 3., 4., 5., 6., 7.};
  SfBufferView view = {samples, 8, 1, 8};
  BufplayState state = {0};

  assert_sample(play(&state, &view, 1., 0., -1., 2., 1.), 0.);
  assert_sample(play(&state, &view, 1., 0., -1., 2., 0.), 1.);
}

static void test_duration_uses_sample_rate(void) {
  const double samples[] = {0.,  1.,  2.,  3.,  4.,  5.,  6.,  7.,
                            8.,  9.,  10., 11., 12., 13., 14., 15.};
  SfBufferView view = {samples, 16, 1, 8};
  BufplayState state = {0};

  assert_sample(play(&state, &view, 1., 0.25, 0.25, 0.5, 1.), 4.);
  assert_sample(play(&state, &view, 1., 0.25, 0.25, 0.5, 0.), 5.);
  assert_sample(play(&state, &view, 1., 0.25, 0.25, 0.5, 0.), 6.);
  assert_sample(play(&state, &view, 1., 0.25, 0.25, 0.5, 0.), 7.);
  assert_sample(play(&state, &view, 1., 0.25, 0.25, 0.5, 0.), 4.);
}

static void test_fractional_wrap(void) {
  double samples[] = {0., 2., 4., 6.};
  SfBufferView view = {samples, 4, 1, 8};
  BufplayState state = {0};
  assert_sample(play(&state, &view, -0.5, 0., 0., 0.5, 1.), 0.);
  assert_sample(play(&state, &view, -0.5, 0., 0., 0.5, 0.), 3.);
  assert_sample(audio_jit_read_linear(samples, 4, -0.5), 3.);
  assert_sample(audio_jit_read_linear(samples, 4, 8.5), 1.);
}

// Audition outside the range, then wrap into the selected loop.
static void test_start_outside_loop(void) {
  const double samples[] = {0., 1., 2., 3., 4., 5., 6., 7.};
  SfBufferView view = {samples, 8, 1, 8};
  BufplayState state = {0};

  assert_sample(play(&state, &view, 1., 0.125, 0.25, 0.5, 1.), 1.);
  assert_sample(play(&state, &view, 1., 0.125, 0.25, 0.5, 0.), 2.);

  assert_sample(play(&state, &view, 1., 0.75, 0.25, 0.5, 1.), 6.);
  assert_sample(play(&state, &view, 1., 0.75, 0.25, 0.5, 0.), 7.);
  assert_sample(play(&state, &view, 1., 0.75, 0.25, 0.5, 0.), 2.);

  assert_sample(play(&state, &view, 0.5, 0.875, 0.25, 0.5, 1.), 7.);
  assert_sample(play(&state, &view, 0.5, 0.875, 0.25, 0.5, 0.), 4.5);
  assert_sample(play(&state, &view, 0.5, 0.875, 0.25, 0.5, 0.), 2.);
}

int main(void) {
  test_start_outside_loop();
  test_fractional_wrap();
  test_forward_loop();
  test_reverse_loop();
  test_points_are_clamped();
  test_duration_uses_sample_rate();
  return 0;
}
