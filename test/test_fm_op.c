#include "../libs/audio_jit/osc_kernels.c"
#include <assert.h>
#include <time.h>

static const double sample_period = 1.0 / 48000.0;
static const double tau = 6.28318530717958647692;
static const double lookup_tolerance = 0.000002;
static const int check_samples = 48000;
static const int bench_samples = 5000000;
static volatile double bench_result;

/* Compare against ideal PM, including negative frequencies and multi-cycle wraps. */
static void check_wave(double frequency) {
  FmOpState state = {0};
  double phase = 0.0;
  for (int i = 0; i < check_samples; i++) {
    double modulation = 3.7 * sin(i * 0.017);
    double expected = sin(tau * (phase + modulation));
    double actual = ylc_audio_fm_op_kernel(&state, sample_period, frequency,
                                          modulation);
    assert(fabs(expected - actual) < lookup_tolerance);
    phase += frequency * sample_period;
    phase -= floor(phase);
    assert(fabs(state.phase - phase) < 0.000000001);
    assert(state.phase >= 0.0 && state.phase < 1.0);
  }
}

/* A reproducible hot-loop comparison; report both timings without a speed threshold. */
static void benchmark(void) {
  FmOpState state = {0};
  double sum = 0.0;
  clock_t start = clock();
  for (int i = 0; i < bench_samples; i++) {
    double modulation = (i % 1000) * 0.001 - 0.5;
    sum += ylc_audio_fm_op_kernel(&state, sample_period, 440.0, modulation);
  }
  bench_result = sum;
  double table_seconds = (double)(clock() - start) / CLOCKS_PER_SEC;

  PhasorState phasor = {0};
  sum = 0.0;
  start = clock();
  for (int i = 0; i < bench_samples; i++) {
    double modulation = (i % 1000) * 0.001 - 0.5;
    double phase = ylc_audio_phasor_kernel(&phasor, sample_period, 440.0);
    sum += sin(tau * (phase + modulation));
  }
  bench_result = sum;
  double sine_seconds = (double)(clock() - start) / CLOCKS_PER_SEC;
  printf("fm_op %.4fs; phasor + sin %.4fs (%d samples)\n",
         table_seconds, sine_seconds, bench_samples);
}

int main(void) {
  check_wave(440.0);
  check_wave(-440.0);
  check_wave(120000.0);
  check_wave(-120000.0);
  check_wave(0.0);
  FmOpState state = {0};
  assert(fabs(ylc_audio_fm_op_kernel(&state, sample_period, 0.0, 0.25) - 1.0)
         < lookup_tolerance);
  assert(state.phase == 0.0);
  benchmark();
  puts("fm_op: passed");
  return 0;
}
