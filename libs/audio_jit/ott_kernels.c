#include "./ott_kernels.h"
#include <math.h>

#define OTT_BAND_COUNT 3

static inline double ott_clamp(double value, double lo, double hi) {
  if (value < lo) {
    return lo;
  }
  if (value > hi) {
    return hi;
  }
  return value;
}

// Each crossover shares its denominator across both paths and stages.
static inline OttCrossover ott_coeffs(double spf, double frequency) {
  const double sqrt_two = 1.4142135623730951;
  double warp = 1.0 / tan(M_PI * frequency * spf);
  double warp_squared = warp * warp;
  double mult = 1.0 / (1.0 + sqrt_two * warp + warp_squared);
  return (OttCrossover){
      .low_b0 = mult,
      .high_b0 = warp_squared * mult,
      .a1 = 2.0 * (1.0 - warp_squared) * mult,
      .a2 = (1.0 - sqrt_two * warp + warp_squared) * mult,
  };
}

static inline double ott_stage(double input, const OttCrossover *c,
                               double b0, double b1, double *x1, double *x2,
                               double *y1, double *y2) {
  double output = b0 * input + b1 * *x1 + b0 * *x2 - c->a1 * *y1 - c->a2 * *y2;
  *x2 = *x1;
  *x1 = input;
  *y2 = *y1;
  *y1 = output;
  return output;
}

static inline void ott_split(OttState *s, double spf, double low_freq,
                             double high_freq, double input, double *low,
                             double *mid, double *high) {
  // Retuning resets both histories, but only changed cutoffs need new coefficients.
  int low_changed = s->spf != spf || s->low_frequency != low_freq;
  int high_changed = s->spf != spf || s->high_frequency != high_freq;
  if (low_changed || high_changed) {
    OttCrossover lo = low_changed ? ott_coeffs(spf, low_freq) : s->low_cross;
    OttCrossover hi = high_changed ? ott_coeffs(spf, high_freq) : s->high_cross;
    *s = (OttState){.spf = spf,
                    .low_frequency = low_freq,
                    .high_frequency = high_freq,
                    .low_cross = lo,
                    .high_cross = hi};
  }

  const OttCrossover *c = &s->low_cross;
  *low = *high = isfinite(input) ? input : 0.;
  for (int i = 0; i < 2; i++) {
    *low = ott_stage(*low, c, c->low_b0, 2. * c->low_b0, &s->low_x1[i],
                     &s->low_x2[i], &s->low_y1[i], &s->low_y2[i]);
    *high = ott_stage(*high, c, c->high_b0, -2. * c->high_b0, &s->high_x1[i],
                      &s->high_x2[i], &s->high_y1[i], &s->high_y2[i]);
  }

  c = &s->high_cross;
  *mid = *high;
  for (int i = 2; i < 4; i++) {
    *mid = ott_stage(*mid, c, c->low_b0, 2. * c->low_b0, &s->low_x1[i],
                     &s->low_x2[i], &s->low_y1[i], &s->low_y2[i]);
    *high = ott_stage(*high, c, c->high_b0, -2. * c->high_b0, &s->high_x1[i],
                      &s->high_x2[i], &s->high_y1[i], &s->high_y2[i]);
  }
}

static inline double audio_jit_ott_band(double sample, double spf, int band,
                                        double depth, double upward,
                                        double downward, double attack,
                                        double release, OttState *state) {
  static const double lower_thresholds[OTT_BAND_COUNT] = {-35.0, -36.0, -35.0};
  static const double upper_thresholds[OTT_BAND_COUNT] = {-28.0, -25.0, -30.0};
  static const double lower_ratios[OTT_BAND_COUNT] = {0.8, 0.8, 0.8};
  static const double upper_ratios[OTT_BAND_COUNT] = {0.9, 0.857, 1.0};
  static const double attack_ms[OTT_BAND_COUNT] = {2.8, 1.4, 0.7};
  static const double release_ms[OTT_BAND_COUNT] = {40.0, 28.0, 15.0};
  static const double output_gains[OTT_BAND_COUNT] = {16.3, 11.7, 16.3};
  const double min_envelope_samples = 5.0;
  const double milliseconds_per_second = 1000.0;
  const double min_threshold_db = -100.0;
  const double max_threshold_db = 12.0;
  const double min_envelope_power = 1e-24;
  const double max_compressor_gain = 32.0;

  double lower_db =
      ott_clamp(lower_thresholds[band], min_threshold_db, max_threshold_db);
  double upper_db =
      ott_clamp(upper_thresholds[band], min_threshold_db, max_threshold_db);
  double lower_threshold = pow(10.0, lower_db * 0.1);
  double upper_threshold = pow(10.0, upper_db * 0.1);
  double attack_samples = attack_ms[band] * spf * milliseconds_per_second *
                          exp(ott_clamp(attack, 0.0, 1.0) * 8.0 - 4.0);
  double release_samples = release_ms[band] * spf * milliseconds_per_second *
                           exp(ott_clamp(release, 0.0, 1.0) * 8.0 - 4.0);
  if (attack_samples < min_envelope_samples) {
    attack_samples = min_envelope_samples;
  }
  if (release_samples < min_envelope_samples) {
    release_samples = min_envelope_samples;
  }

  double squared = sample * sample;
  double up_samples =
      squared > state->up_env[band] ? attack_samples : release_samples;
  double down_samples =
      squared > state->down_env[band] ? attack_samples : release_samples;
  state->up_env[band] =
      (squared + state->up_env[band] * up_samples) / (up_samples + 1.0);
  state->down_env[band] =
      (squared + state->down_env[band] * down_samples) / (down_samples + 1.0);
  if (state->up_env[band] > lower_threshold) {
    state->up_env[band] = lower_threshold;
  }
  if (state->down_env[band] < upper_threshold) {
    state->down_env[band] = upper_threshold;
  }
  if (state->up_env[band] < min_envelope_power) {
    state->up_env[band] = min_envelope_power;
  }
  if (state->down_env[band] < min_envelope_power) {
    state->down_env[band] = min_envelope_power;
  }

  double up_ratio = lower_ratios[band] * ott_clamp(depth, 0.0, 1.0) *
                    ott_clamp(upward, 0.0, 2.0) * 0.5;
  double down_ratio = upper_ratios[band] * ott_clamp(depth, 0.0, 1.0) *
                      ott_clamp(downward, 0.0, 2.0) * 0.5;
  double gain = pow(lower_threshold / state->up_env[band], up_ratio) *
                pow(upper_threshold / state->down_env[band], down_ratio);
  if (!isfinite(gain) || gain > max_compressor_gain) {
    gain = max_compressor_gain;
  }
  gain *= pow(10.0, output_gains[band] * 0.05);
  return sample * gain;
}

/* Three-band OTT based on Vital's multiband compressor. The fixed crossover
   frequencies and band defaults mirror vitOTTx; controls scale its depth and
   envelope settings without carrying any UI or plugin framework code. */
__attribute__((always_inline)) double
audio_jit_ott_process(OttState *state, double spf, double depth,
                      double upward, double downward, double attack,
                      double release, double low_cross_frequency,
                      double high_cross_frequency, double input) {
  if (!state || spf <= 0.0 || !isfinite(spf) ||
      !isfinite(low_cross_frequency) || !isfinite(high_cross_frequency) ||
      low_cross_frequency <= 0.0 || high_cross_frequency <= low_cross_frequency ||
      high_cross_frequency >= 0.5 / spf) {
    return input;
  }

  double low, mid, high;
  ott_split(state, spf, low_cross_frequency, high_cross_frequency, input,
            &low, &mid, &high);

  return audio_jit_ott_band(low, spf, 0, depth, upward, downward, attack,
                            release, state) +
         audio_jit_ott_band(mid, spf, 1, depth, upward, downward, attack,
                            release, state) +
         audio_jit_ott_band(high, spf, 2, depth, upward, downward, attack,
                            release, state);
}

__attribute__((always_inline)) double
ylc_audio_ott_kernel(OttState *state, double spf, double depth, double upward,
                     double downward, double attack, double release,
                     double input) {
  return audio_jit_ott_process(state, spf, depth, upward, downward, attack,
                               release, 120.0, 2500.0, input);
}

__attribute__((always_inline)) double
ylc_audio_ott_freq_kernel(OttState *state, double spf, double depth,
                          double upward, double downward, double attack,
                          double release, double low_frequency,
                          double high_frequency, double input) {
  return audio_jit_ott_process(state, spf, depth, upward, downward, attack,
                               release, low_frequency, high_frequency, input);
}

static inline double audio_jit_lr_band(double sample, double spf, int band,
                                       double thresh, double ratio,
                                       double attack, double release,
                                       OttState *state) {
  static const double attack_ms[OTT_BAND_COUNT] = {2.8, 1.4, 0.7};
  static const double release_ms[OTT_BAND_COUNT] = {40.0, 28.0, 15.0};
  const double min_envelope_samples = 5.0;
  const double min_envelope_power = 1e-24;
  double threshold = pow(10.0, ott_clamp(thresh, -100.0, 12.0) * 0.1);
  double attack_samples = attack_ms[band] * spf * 1000.0 *
                          exp(ott_clamp(attack, 0.0, 1.0) * 8.0 - 4.0);
  double release_samples = release_ms[band] * spf * 1000.0 *
                           exp(ott_clamp(release, 0.0, 1.0) * 8.0 - 4.0);
  if (attack_samples < min_envelope_samples) {
    attack_samples = min_envelope_samples;
  }
  if (release_samples < min_envelope_samples) {
    release_samples = min_envelope_samples;
  }

  double squared = sample * sample;
  double samples =
      squared > state->down_env[band] ? attack_samples : release_samples;
  state->down_env[band] =
      (squared + state->down_env[band] * samples) / (samples + 1.0);
  if (state->down_env[band] < threshold) {
    state->down_env[band] = threshold;
  }
  if (state->down_env[band] < min_envelope_power) {
    state->down_env[band] = min_envelope_power;
  }

  double compression = 1.0 - 1.0 / ott_clamp(ratio, 1.0, 100.0);
  double gain = pow(threshold / state->down_env[band], compression);
  if (!isfinite(gain)) {
    gain = 1.0;
  }
  return sample * gain;
}

/* Three-band downward compressor with Linkwitz-Riley 4th-order crossovers. */
__attribute__((always_inline)) double
ylc_audio_lr_comp_kernel(OttState *state, double spf, double thresh,
                         double ratio, double attack, double release,
                         double input) {
  const double low_cross_frequency = 120.0;
  const double high_cross_frequency = 2500.0;

  if (!state || spf <= 0.0 || !isfinite(spf)) {
    return input;
  }

  double low, mid, high;
  ott_split(state, spf, low_cross_frequency, high_cross_frequency, input,
            &low, &mid, &high);

  return audio_jit_lr_band(low, spf, 0, thresh, ratio, attack, release, state) +
         audio_jit_lr_band(mid, spf, 1, thresh, ratio, attack, release, state) +
         audio_jit_lr_band(high, spf, 2, thresh, ratio, attack, release, state);
}
