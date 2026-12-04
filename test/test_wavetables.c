#include "../libs/audio_jit/osc_kernels.c"
#include <assert.h>

enum { SAMPLES = 8192 };
static const double rate = 48000.;
static const double tau = 6.283185307179586;

static double alias_energy(const double *samples, int bin) {
  double total = 0., dc = 0., harmonic_energy = 0.;
  for (int i = 0; i < SAMPLES; ++i) {
    total += samples[i] * samples[i];
    dc += samples[i];
  }
  int harmonics = (SAMPLES / 2 - 1) / bin;
  for (int n = 1; n <= harmonics; ++n) {
    double real = 0., imaginary = 0.;
    for (int i = 0; i < SAMPLES; ++i) {
      double phase = tau * n * bin * i / SAMPLES;
      real += samples[i] * cos(phase);
      imaginary += samples[i] * sin(phase);
    }
    harmonic_energy += 2. * (real * real + imaginary * imaginary) / (SAMPLES * SAMPLES);
  }
  return fmax(0., total / SAMPLES - dc * dc / (SAMPLES * SAMPLES) - harmonic_energy);
}

static void check_spectrum(int bin) {
  double saw[SAMPLES], raw_saw[SAMPLES], pulse[SAMPLES], raw_pulse[SAMPLES];
  double freq = bin * rate / SAMPLES;
  const double duty = 0.3;
  for (int i = 0; i < SAMPLES; ++i) {
    double phase = (double)(i * bin % SAMPLES) / SAMPLES;
    saw[i] = ylc_audio_saw_at_kernel(NULL, 1. / rate, freq, phase);
    pulse[i] = ylc_audio_saw_at_kernel(NULL, 1. / rate, freq, phase - duty) - saw[i];
    raw_saw[i] = 2. * phase - 1.;
    raw_pulse[i] = phase < duty ? 2. * (1. - duty) : -2. * duty;
  }
  double saw_alias = alias_energy(saw, bin), pulse_alias = alias_energy(pulse, bin);
  double raw_saw_alias = alias_energy(raw_saw, bin), raw_pulse_alias = alias_energy(raw_pulse, bin);
  assert(raw_saw_alias > 1e-6 && raw_pulse_alias > 1e-6);
  assert(saw_alias < raw_saw_alias * 0.001);
  assert(pulse_alias < raw_pulse_alias * 0.001);
}

int main(void) {
  check_spectrum(43);
  check_spectrum(299);
  check_spectrum(1301);
  for (int level = 0; level < WT_LEVELS; ++level) {
    double freq = 0.45 * rate / wt_limits[level];
    double below = ylc_audio_saw_at_kernel(NULL, 1. / rate, freq * (1. - 1e-9), 0.137);
    double above = ylc_audio_saw_at_kernel(NULL, 1. / rate, freq * (1. + 1e-9), 0.137);
    assert(fabs(below - above) < 1e-6);
  }
  for (int i = -20; i < 20; ++i) {
    double phase = i * 0.17;
    double wrapped = phase - floor(phase);
    assert(fabs(ylc_audio_saw_at_kernel(NULL, 1. / rate, -440., phase) -
                ylc_audio_saw_at_kernel(NULL, 1. / rate, 440., wrapped)) < 1e-12);
    assert(isfinite(ylc_audio_triangle_at_kernel(NULL, 1. / rate, 440., phase)));
  }
  assert(ylc_audio_saw_at_kernel(NULL, 1. / rate, rate, 0.1) == 0.);
  assert(ylc_audio_saw_at_kernel(NULL, 1. / rate, NAN, 0.1) == 0.);
  assert(ylc_audio_saw_at_kernel(NULL, 1. / rate, 440., INFINITY) == 0.);
  assert(isfinite(ylc_audio_saw_at_kernel(NULL, 1. / rate, 0., 0.1)));
  puts("Pitch-selected wavetables: passed (saw/PWM alias energy reduced >30 dB)");
  return 0;
}
