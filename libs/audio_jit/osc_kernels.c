#include "./osc_kernels.h"
#include "./ott_kernels.c"
#include "./ott_kernels.h"
#include "node.h"
#include "sf_buffer.h"
#include "ylc_datatypes.h"
#include <float.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

// Link node access into each voice so LLVM can inline it in JIT and native
// code.
__attribute__((always_inline)) double
ylc_read_inlet_node_lane_i32(void *node, int frame, int lane) {
  return node_read_lane(node, frame, lane);
}

__attribute__((always_inline)) void *ylc_get_output_buf(void *node) {
  return ((Node *)node)->output.buf;
}

__attribute__((always_inline)) void *ylc_audio_node_inline_state(void *node) {
  return node_state(node);
}

void ylc_audio_set_callbacks(Node *node, node_state_init_func_t init,
                             block_perform_func_t block) {
  if (node) {
    node->state_init = init;
    node->block_perform = block;
  }
}

// Specialize the loop with the voice's constant frame function before inlining.
__attribute__((always_inline)) void
ylc_audio_render_block(frame_perform_func_t perform, void *node, void *state,
                       void *inputs, int begin, int end, double spf) {
  for (int frame = begin; frame < end; frame++) {
    perform(node, state, inputs, frame, spf);
  }
}

static inline double audio_jit_wrap_index(double index, double size) {
  if (index >= 0. && index < size) {
    return index;
  }
  return index - floor(index / size) * size;
}

// Keep fmod's signed remainder for reverse and multi-cycle steps.
static inline double phase_remainder(double phase) {
  return fabs(phase) < 1. ? phase : fmod(phase, 1.);
}

static inline double *audio_jit_array_data(int32_t offset, double *data) {
  return data ? data + offset : NULL;
}

static inline double audio_jit_lerp(double a, double b, double t) {
  return a + ((b - a) * t);
}

/* Random draws inside kernels use per-instance state (see
   audio_jit_rng_next); no kernel may edit process globals. */

/* Per-instance RNG: splitmix64 over an instance-owned uint64. Zero state
   (fresh init) self-seeds from the state address, which is unique per
   instance even when kernel code is duplicated across JIT modules, so
   every ugen owns an independent sequence, safe across audio workers. */
static inline uint64_t audio_jit_rng_next(uint64_t *rng) {
  if (*rng == 0) {
    *rng = (uint64_t)(uintptr_t)rng ^ 0x9E3779B97F4A7C15ULL;
  }

  *rng += 0x9E3779B97F4A7C15ULL;
  uint64_t z = *rng;
  z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
  z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
  return z ^ (z >> 31);
}

/* Uniform double in [lo, hi) from a 53-bit draw. */
static inline double audio_jit_rng_range(uint64_t *rng, double lo, double hi) {
  double unit = (double)(audio_jit_rng_next(rng) >> 11) / 9007199254740992.0;
  return lo + unit * (hi - lo);
}

static inline int audio_jit_rising_edge(double trig, double prev_trig) {
  return prev_trig < 0.5 && trig >= 0.5;
}

static inline double audio_jit_clamp(double value, double lo, double hi) {
  if (value < lo) {
    return lo;
  }
  if (value > hi) {
    return hi;
  }
  return value;
}

/* A Blackman-windowed sinc supplies each phase of an 8x resampler. */
static double fir8_tap(int tap) {
  const double cutoff = 0.45 / FIR8_FACTOR;
  const int midpoint = (FIR8_TAPS - 1) / 2;
  double offset = tap - midpoint;
  double sinc = offset == 0.
                    ? 2. * cutoff
                    : sin(2. * M_PI * cutoff * offset) / (M_PI * offset);
  double angle = 2. * M_PI * tap / (FIR8_TAPS - 1);
  return sinc * (0.42 - 0.5 * cos(angle) + 0.08 * cos(2. * angle));
}

/* Each unrolled phase owns its history; sum reversed phases to decimate. */
double ylc_audio_fir8_kernel(Fir8State *state, double spf, double phase,
                             double input) {
  int lane = (int)audio_jit_clamp(phase, 0., FIR8_FACTOR - 1);
  if (!state->initialized || state->phase != lane) {
    double sum = 0.;
    for (int tap = 0; tap < FIR8_TAPS; tap++) {
      sum += fir8_tap(tap);
    }
    for (int i = 0; i < FIR8_PHASE_TAPS; i++) {
      int tap = lane + i * FIR8_FACTOR;
      state->coefficients[i] =
          tap < FIR8_TAPS ? FIR8_FACTOR * fir8_tap(tap) / sum : 0.;
    }
    state->phase = lane;
    state->initialized = 1;
  }

  state->history[state->position] = input;
  double output = 0.;
  int read = state->position;
  for (int i = 0; i < FIR8_PHASE_TAPS; i++) {
    output += state->coefficients[i] * state->history[read];
    read = read == 0 ? FIR8_PHASE_TAPS - 1 : read - 1;
  }
  state->position = (state->position + 1) % FIR8_PHASE_TAPS;
  return output;
}

/* SPDX-License-Identifier: MPL-2.0
 * Copyright (C) 2026 swtdr34mz (KONSEQUENT 73)
 * Adapted from dsp/konsequent.c, 70299fd51df7f97b08dc21bb4a40802d88d1f2c7.
 * https://github.com/swtdr34mz-afk/Konsequent-37 */
static double ks_blep(double t, double dt) {
  if (t < dt) {
    t /= dt;
    return t + t - t * t - 1.;
  }
  if (t > 1. - dt) {
    t = (t - 1.) / dt;
    return t * t + t + t + 1.;
  }
  return 0.;
}

static double ks_blamp(double t, double dt) {
  if (t < dt) {
    t = t / dt - 1.;
    return -t * t * t / 3.;
  }
  if (t > 1. - dt) {
    t = (t - 1.) / dt + 1.;
    return t * t * t / 3.;
  }
  return 0.;
}

static double ks_pulse(double phase, double dt, double width) {
  double q = phase + 1. - width;
  q -= floor(q);
  return (phase < width ? 1. : -1.) + ks_blep(phase, dt) - ks_blep(q, dt) -
         (2. * width - 1.);
}

static double ks_soft(double x) {
  x = audio_jit_clamp(x, -3., 3.);
  double squared = x * x;
  return x * (27. + squared) / (27. + 9. * squared);
}

/* Host-rate ladder; all four stages run even when an earlier output is
 * selected. */
double ylc_audio_ks_ladder_kernel(KsLadderState *state, double spf,
                                  double cutoff, double resonance, double slope,
                                  double input) {
  const int stages = KS_LADDER_STAGES;
  double hz = audio_jit_clamp(cutoff, 8., 0.42 / spf);
  double g = 1. - exp(-2. * M_PI * hz * spf);
  double res = 1.45 * audio_jit_clamp(resonance, 0., 1.);
  double feedback = 0.5 * (state->y[stages - 1] + state->feedback);
  state->feedback = state->y[stages - 1];
  double excitation = input * 0.36;
  double stage = ks_soft(excitation * (1. + 1.2 * res) -
                         4. * res * (feedback - 0.22 * excitation));
  for (int i = 0; i < stages; i++) {
    state->y[i] += g * (stage - state->ty[i]);
    state->ty[i] = stage = ks_soft(state->y[i]);
  }
  int output = (int)audio_jit_clamp(slope, 0., stages - 1);
  return state->y[output] * (1. + 0.55 * res) * (output == 0 ? 0.85 : 1.);
}

typedef struct {
  double a1;
  double a2;
  double a3;
  double m0;
  double m1;
  double m2;
} ScreamCoeffs;

static ScreamCoeffs scream_coeffs(double cutoff, double q, double spf,
                                  int highpass) {
  const double svf_scale = 1.27;
  double g = tan(M_PI * 0.5 * svf_scale * cutoff * spf);
  double k = 1. / q;
  double a1 = 1. / (1. + g * (g + k));
  double a2 = g * a1;
  double a3 = g * a2;
  if (highpass) {
    return (ScreamCoeffs){a1, a2, a3, 1., -k, -1.};
  }
  return (ScreamCoeffs){a1, a2, a3, 0., 0., 1.};
}

static double scream_filter(double input, const ScreamCoeffs *coeffs,
                            double *state) {
  double v3 = input - state[1];
  double v1 = coeffs->a1 * state[0] + coeffs->a2 * v3;
  double v2 = state[1] + coeffs->a2 * state[0] + coeffs->a3 * v3;
  state[0] = 2. * v1 - state[0];
  state[1] = 2. * v2 - state[1];
  return coeffs->m0 * input + coeffs->m1 * v1 + coeffs->m2 * v2;
}

static double scream_soft_limit(double value, double limit) {
  return limit * tanh(value / limit);
}

/* MIT-licensed rational Li2 approximation used by second-order ADAA. */
static double audio_jit_li2(double x) {
  static const double p[] = {0.9999999999999999502, -2.6883926818565423430,
                             2.6477222699473109692, -1.1538559607887416355,
                             0.2088607795020607837, -0.0108597771341524631};
  static const double q[] = {1.,
                             -2.9383926818565635485,
                             3.2712093293018635389,
                             -1.7076702173954289421,
                             0.41596017228400603836,
                             -0.039801343754084482956,
                             0.0008274366897446665903};
  const double pi_squared = M_PI * M_PI;
  double y = 0.;
  double r = 0.;
  double sign = 1.;

  if (x < -1.) {
    double l = log(1. - x);
    y = 1. / (1. - x);
    r = -pi_squared / 6. + l * (0.5 * l - log(-x));
  } else if (x == -1.) {
    return -pi_squared / 12.;
  } else if (x < 0.) {
    double l = log1p(-x);
    y = x / (x - 1.);
    r = -0.5 * l * l;
    sign = -1.;
  } else if (x == 0.) {
    return 0.;
  } else if (x < 0.5) {
    y = x;
  } else if (x < 1.) {
    y = 1. - x;
    r = pi_squared / 6. - log(x) * log1p(-x);
    sign = -1.;
  } else if (x == 1.) {
    return pi_squared / 6.;
  } else if (x < 2.) {
    double l = log(x);
    y = 1. - 1. / x;
    r = pi_squared / 6. - l * (log(y) + 0.5 * l);
  } else {
    double l = log(x);
    y = 1. / x;
    r = pi_squared / 3. - 0.5 * l * l;
    sign = -1.;
  }

  double y2 = y * y;
  double y4 = y2 * y2;
  double numerator =
      p[0] + y * p[1] + y2 * (p[2] + y * p[3]) + y4 * (p[4] + y * p[5]);
  double denominator = q[0] + y * q[1] + y2 * (q[2] + y * q[3]) +
                       y4 * (q[4] + y * (q[5] + y * q[6]));
  return r + sign * y * numerator / denominator;
}

static double audio_jit_tanh_ad2(double x) {
  const double pi_squared = M_PI * M_PI;
  const double log_two = 0.69314718055994530942;
  double li =
      x >= 0. ? audio_jit_li2(-exp(-2. * x))
              : -pi_squared / 6. - 2. * x * x + -audio_jit_li2(-exp(2. * x));
  return 0.5 * x * x - x * log_two + 0.5 * li + pi_squared / 24.;
}

static double audio_jit_tanh_ad1(double x) {
  double magnitude = fabs(x);
  return magnitude + log1p(exp(-2. * magnitude)) - log(2.);
}

static double audio_jit_adaa_tanh(AdaaTanhState *state, double input) {
  const double tolerance = 1e-5;
  double ad2_x0 = audio_jit_tanh_ad2(input);
  double d1;
  if (fabs(input - state->x1) < tolerance) {
    d1 = tanh(0.5 * (input + state->x1));
  } else {
    d1 = (ad2_x0 - state->ad2_x1) / (input - state->x1);
  }

  double output;
  if (fabs(input - state->x2) < tolerance) {
    double x_bar = 0.5 * (input + state->x2);
    double delta = x_bar - state->x1;
    if (fabs(delta) < tolerance) {
      output = tanh(0.5 * (x_bar + state->x1));
    } else {
      double ad1 = audio_jit_tanh_ad1(x_bar);
      double ad2 = audio_jit_tanh_ad2(x_bar);
      output = 2. / delta * (ad1 + (state->ad2_x1 - ad2) / delta);
    }
  } else {
    output = 2. / (input - state->x2) * (d1 - state->d2);
  }

  state->d2 = d1;
  state->x2 = state->x1;
  state->x1 = input;
  state->ad2_x1 = ad2_x0;
  return output;
}

double ylc_audio_adaa_tanh_kernel(AdaaTanhState *state, double spf,
                                  double input) {
  (void)spf;
  return state ? audio_jit_adaa_tanh(state, input) : input;
}

/* Scream's nonlinear LP/HP feedback path, without its modulation layer. */
double ylc_audio_scream_filter_kernel(ScreamState *state, double spf,
                                      double cutoff, double scream,
                                      double resonance, double input_gain,
                                      double input) {
  if (!state || spf <= 0. || !isfinite(spf)) {
    return input;
  }

  const double midi_20_hz = 15.486820576352429;
  const double midi_20_khz = 135.0762319922975;
  const double midi_hp_min = midi_20_hz - 12.;
  const double lp_q = 0.7071067811865476;
  const double envelope_time_constant = -0.9996723408132061;
  const double min_cutoff = 5.;
  const double max_cutoff = fmin(20000., 0.49 / spf);
  double lp_midi =
      audio_jit_lerp(midi_20_hz, midi_20_khz, audio_jit_clamp(cutoff, 0., 1.));
  double hp_midi =
      audio_jit_lerp(midi_hp_min, midi_20_khz, audio_jit_clamp(scream, 0., 1.));
  hp_midi -= midi_20_khz - lp_midi;

  double lp_hz = audio_jit_clamp(440. * pow(2., (lp_midi - 69.) / 12.),
                                 min_cutoff, max_cutoff);
  double hp_hz = audio_jit_clamp(440. * pow(2., (hp_midi - 69.) / 12.),
                                 min_cutoff, max_cutoff);
  double amount = audio_jit_clamp(resonance, 0., 1.);
  double hp_q = audio_jit_lerp(lp_q, 1.4142135623730951, amount);
  double feedback_gain = pow(10., audio_jit_lerp(-12., 12., amount) / 20.);
  double input_gain_linear =
      pow(10.,
          audio_jit_lerp(-72., 24., audio_jit_clamp(input_gain, 0., 1.)) / 20.);
  ScreamCoeffs lp = scream_coeffs(lp_hz, lp_q, spf, 0);
  ScreamCoeffs hp = scream_coeffs(hp_hz, hp_q, spf, 1);
  double x = isfinite(input) ? input * input_gain_linear : 0.;
  double feedback_attack = exp(envelope_time_constant);
  double feedback_release = exp(envelope_time_constant * spf / 0.001);
  double y = tanh(x + state->feedback);
  y = scream_filter(y, &lp, state->lp);
  y = scream_soft_limit(y, 1.);

  double feed = scream_filter(y * feedback_gain, &hp, state->hp);
  feed = scream_soft_limit(feed, 4.);
  feed = tanh(feed);

  double peak = fabs(x);
  state->peak = peak > state->peak ? feedback_attack * state->peak +
                                         (1. - feedback_attack) * peak
                                   : feedback_release * state->peak;
  double peak_db = 20. * log10(state->peak > 1e-12 ? state->peak : 1e-12);
  double reduction_db = peak_db < -120. ? peak_db + 120. : 0.;
  double reduction_gain =
      reduction_db < -140. ? 0. : pow(10., reduction_db / 20.);
  state->feedback = feed * reduction_gain;
  return y;
}

/* The source's 2x polyphase half-band decimator keeps aliases out of the graph.
 */
static double ks_down(KsOscState *state, double in0, double in1) {
  static const double coefficients[KS_HB_STAGES] = {
      0.035572986325, 0.132792135946, 0.268223042129, 0.415490782908,
      0.554392021337, 0.674172987728, 0.772192382352, 0.850958174092,
      0.915586680728, 0.972370292771};
  double branch[KS_OVERSAMPLE] = {in1, in0};
  for (int i = 0; i < KS_HB_STAGES; i++) {
    int lane = i % KS_OVERSAMPLE;
    double input = branch[lane];
    double output = (input - state->hb_y[i]) * coefficients[i] + state->hb_x[i];
    state->hb_x[i] = input;
    state->hb_y[i] = output;
    branch[lane] = output;
  }
  return 0.5 * (branch[0] + branch[1]);
}

/* Keep the source's morph, ramp curvature and 15 kHz edge rounding. */
static double ks_osc_tick(KsOscState *state, double spf, double freq,
                          double wave, double master) {
  const double third = 1. / 3.;
  const double max_step = 0.45;
  const double edge_hz = 15000.;
  double dt = audio_jit_clamp(freq * spf, 0., max_step);
  wave = audio_jit_clamp(wave, 0., 1.);
  double p = state->phase;
  double width =
      wave < 2. * third ? 0.5 : 0.5 - 0.44 * (wave - 2. * third) * 3.;
  double saw = 2. * p - 1. - ks_blep(p, dt);
  saw += 0.07 * (saw * saw - 0.3333);
  double square = ks_pulse(p, dt, width) * 0.85;
  double h = p + 0.5;
  h -= floor(h);
  double tri =
      1. - 4. * fabs(p - 0.5) + 4. * dt * (ks_blamp(p, dt) - ks_blamp(h, dt));
  double sample = square;
  if (wave < third) {
    sample = audio_jit_lerp(tri, saw, wave * 3.);
  } else if (wave < 2. * third) {
    sample = audio_jit_lerp(saw, square, (wave - third) * 3.);
  }
  state->edge +=
      (sample - state->edge) * (1. - exp(-2. * M_PI * edge_hz * spf));

  state->phase += dt;
  state->phase -= floor(state->phase);
  double master_dt = audio_jit_clamp(master * spf, 0., max_step);
  state->master += master_dt;
  if (state->master >= 1.) {
    state->master -= 1.;
    state->phase = state->master / master_dt * dt;
  }
  return state->edge;
}

double ylc_audio_ks_osc_kernel(KsOscState *state, double spf, double freq,
                               double wave, double master) {
  double inner_spf = spf / KS_OVERSAMPLE;
  double first = ks_osc_tick(state, inner_spf, freq, wave, master);
  double second = ks_osc_tick(state, inner_spf, freq, wave, master);
  return ks_down(state, first, second);
}

/* Input is the main oscillator's Hz; the sub runs one octave below it. */
double ylc_audio_ks_sub_kernel(KsOscState *state, double spf, double freq) {
  const double max_step = 0.45;
  double dt = audio_jit_clamp(freq * spf / KS_OVERSAMPLE, 0., max_step) * 0.5;
  double samples[KS_OVERSAMPLE];
  for (int i = 0; i < KS_OVERSAMPLE; i++) {
    samples[i] = ks_pulse(state->phase, dt, 0.5);
    state->phase += dt;
    state->phase -= floor(state->phase);
  }
  return ks_down(state, samples[0], samples[1]);
}

static inline double audio_jit_curve_interp(double t, double y0, double y1,
                                            double curve) {
  t = audio_jit_clamp(t, 0.0, 1.0);
  if (fabs(curve) < 0.001) {
    return audio_jit_lerp(y0, y1, t);
  }

  double sign = curve > 0.0 ? 1.0 : -1.0;
  double amount = fabs(curve) * 3.0;
  double k = exp(sign * amount);
  double denom = k - 1.0;
  if (fabs(denom) < 1e-12) {
    return audio_jit_lerp(y0, y1, t);
  }

  double curved_t = (exp(sign * amount * t) - 1.0) / denom;
  return audio_jit_lerp(y0, y1, curved_t);
}

static inline void audio_jit_array_env_set_segment(ArrayEnvState *state,
                                                   int32_t segment,
                                                   int32_t size, double *data) {
  int32_t base = segment * 3;
  state->phase = 0.0;
  state->current_segment = segment;
  state->start = data[base];
  state->time = data[base + 1];
  state->curve = data[base + 2];
  state->target = data[base + 3];
  (void)size;
}

static inline double audio_jit_array_env_current_value(ArrayEnvState *state) {
  double duration = state->time > 0.0 ? state->time : 0.0;
  double norm_phase = duration > 0.0 ? state->phase / duration : 1.0;
  return audio_jit_curve_interp(norm_phase, state->start, state->target,
                                state->curve);
}

static inline void
audio_jit_array_env_set_custom_segment(ArrayEnvState *state, int32_t segment,
                                       double start, double target, double time,
                                       double curve) {
  state->phase = 0.0;
  state->current_segment = segment;
  state->start = start;
  state->target = target;
  state->time = time;
  state->curve = curve;
}

static inline int32_t audio_jit_array_env_segment_count(int32_t size) {
  return size >= 4 ? (size - 1) / 3 : 0;
}

#define SIN_TABSIZE (1 << 11)
static double sin_table[SIN_TABSIZE] = {
#include "./sin_table.csv"
};

__attribute__((always_inline)) double
ylc_audio_sin_osc_kernel(SinOscState *state, double spf, double freq) {
  const int table_mask = SIN_TABSIZE - 1; // Assuming SIN_TABSIZE is power of 2

  double d_index = state->phase * (SIN_TABSIZE);
  int index = (int)d_index;
  double frac = d_index - index;

  double a = sin_table[index & table_mask];
  double b = sin_table[(index + 1) & table_mask];

  double sample = (1.0 - frac) * a + (frac * b);
  state->phase = phase_remainder(state->phase + freq * spf);

  return sample;
}

/* External phase modulation changes the lookup, never the accumulator. */
__attribute__((always_inline)) double ylc_audio_fm_op_kernel(FmOpState *state,
                                                             double spf,
                                                             double freq,
                                                             double phase_mod) {
  const int table_mask = SIN_TABSIZE - 1;
  double phase = state->phase + phase_mod;
  phase -= floor(phase);

  double position = phase * SIN_TABSIZE;
  int index = (int)position;
  double fraction = position - index;
  double a = sin_table[index & table_mask];
  double b = sin_table[(index + 1) & table_mask];
  double sample = a + fraction * (b - a);

  /* Branch-free wrapping shortens the per-sample phase dependency chain. */
  double next = state->phase + freq * spf;
  state->phase = next - floor(next);
  return sample;
}

/* Estimate frequency from rising zero crossings of an already filtered signal.
 */
__attribute__((always_inline)) double
ylc_audio_zero_xing_freq_kernel(ZeroCrossingState *state, double spf,
                                double input) {
  if (!state || spf <= 0.0 || !isfinite(spf) || !isfinite(input)) {
    return 0.0;
  }

  state->samples++;
  if (state->previous <= 0.0 && input > 0.0) {
    int64_t period = state->samples - state->last_crossing;
    if (state->last_crossing > 0 && period > 0) {
      state->frequency = 1.0 / ((double)period * spf);
    }
    state->last_crossing = state->samples;
  }
  state->previous = input;
  return state->frequency;
}

#define SQ_TABSIZE (1 << 11)
static double sq_table[SQ_TABSIZE] = {
#include "./sq_table.csv"
};

__attribute__((always_inline)) double
ylc_audio_sq_osc_kernel(SqOscState *state, double spf, double freq) {

  const int table_mask = SQ_TABSIZE - 1;
  double d_index = state->phase * SQ_TABSIZE;
  int index = (int)d_index;
  double frac = d_index - index;
  double a = sq_table[index & table_mask];
  double b = sq_table[(index + 1) & table_mask];

  double sample = (1.0 - frac) * a + (frac * b);
  state->phase = phase_remainder(state->phase + freq * spf);
  return sample;
}

#define SAW_TABSIZE (1 << 11)
static double saw_table[SAW_TABSIZE] = {
#include "./saw_table.csv"
};

__attribute__((always_inline)) double
ylc_audio_saw_osc_kernel(SawOscState *state, double spf, double freq) {

  const int table_mask = SAW_TABSIZE - 1;
  double d_index = state->phase * SAW_TABSIZE;
  int index = (int)d_index;
  double frac = d_index - index;
  double a = saw_table[index & table_mask];
  double b = saw_table[(index + 1) & table_mask];

  double sample = (1.0 - frac) * a + (frac * b);
  state->phase = phase_remainder(state->phase + freq * spf);
  return sample;
}

__attribute__((always_inline)) double
ylc_audio_pm_osc_kernel(PmOscState *state, double spf, double mod_index,
                        double mod_ratio, double freq) {

  const double table_size = (double)SIN_TABSIZE;
  const int table_mask = SIN_TABSIZE - 1;

  double carrier_freq, modulator_freq;
  double mod_phase_scaled, carrier_phase_scaled;
  int mod_index_int, carrier_index_int;
  double mod_frac, carrier_frac;
  double modulator_value, carrier_value;
  double modulated_phase;

  carrier_freq = freq;

  modulator_freq = carrier_freq * mod_ratio;

  mod_phase_scaled = state->modulator_phase * table_size;
  mod_index_int = (int)mod_phase_scaled;
  mod_frac = mod_phase_scaled - mod_index_int;

  mod_index_int &= table_mask;

  int mod_idx_0 = (mod_index_int - 1) & table_mask;
  int mod_idx_1 = mod_index_int;
  int mod_idx_2 = (mod_index_int + 1) & table_mask;
  int mod_idx_3 = (mod_index_int + 2) & table_mask;

  double mod_y0 = sin_table[mod_idx_0];
  double mod_y1 = sin_table[mod_idx_1];
  double mod_y2 = sin_table[mod_idx_2];
  double mod_y3 = sin_table[mod_idx_3];

  double mod_c0 = mod_y1;
  double mod_c1 = 0.5 * (mod_y2 - mod_y0);
  double mod_c2 = mod_y0 - 2.5 * mod_y1 + 2.0 * mod_y2 - 0.5 * mod_y3;
  double mod_c3 = 0.5 * (mod_y3 - mod_y0) + 1.5 * (mod_y1 - mod_y2);

  modulator_value =
      ((mod_c3 * mod_frac + mod_c2) * mod_frac + mod_c1) * mod_frac + mod_c0;

  modulator_value *= mod_index;

  modulated_phase = state->carrier_phase + modulator_value;
  modulated_phase -= floor(modulated_phase);

  carrier_phase_scaled = modulated_phase * table_size;
  carrier_index_int = (int)carrier_phase_scaled;
  carrier_frac = carrier_phase_scaled - carrier_index_int;

  carrier_index_int &= table_mask;

  int carr_idx_0 = (carrier_index_int - 1) & table_mask;
  int carr_idx_1 = carrier_index_int;
  int carr_idx_2 = (carrier_index_int + 1) & table_mask;
  int carr_idx_3 = (carrier_index_int + 2) & table_mask;

  double carr_y0 = sin_table[carr_idx_0];
  double carr_y1 = sin_table[carr_idx_1];
  double carr_y2 = sin_table[carr_idx_2];
  double carr_y3 = sin_table[carr_idx_3];

  double carr_c0 = carr_y1;
  double carr_c1 = 0.5 * (carr_y2 - carr_y0);
  double carr_c2 = carr_y0 - 2.5 * carr_y1 + 2.0 * carr_y2 - 0.5 * carr_y3;
  double carr_c3 = 0.5 * (carr_y3 - carr_y0) + 1.5 * (carr_y1 - carr_y2);

  carrier_value =
      ((carr_c3 * carrier_frac + carr_c2) * carrier_frac + carr_c1) *
          carrier_frac +
      carr_c0;

  state->modulator_phase += modulator_freq * spf;
  state->modulator_phase -= floor(state->modulator_phase);

  state->carrier_phase += carrier_freq * spf;
  state->carrier_phase -= floor(state->carrier_phase);
  return carrier_value;
}

__attribute__((always_inline)) double
ylc_audio_phasor_kernel(PhasorState *state, double spf, double freq) {
  double phase = state->phase;
  state->phase = phase_remainder(state->phase + freq * spf);
  return phase;
}

__attribute__((always_inline)) double ylc_audio_sweep_kernel(SweepState *state,
                                                             double spf,
                                                             double rate,
                                                             double trig) {
  double value =
      audio_jit_rising_edge(trig, state->prev_trig) ? 0.0 : state->value;
  state->value = value + rate * spf;
  state->prev_trig = trig;
  return value;
}

__attribute__((always_inline)) double
ylc_audio_freq_shift_kernel(FreqShiftState *state, double spf, double freq,
                            double phase_offset, double input) {
  static const double hilbert_gamma[] = {
      0.3609, 2.7412, 11.1573, 44.7581, 179.6242, 798.4578,
      1.2524, 5.5671, 22.3423, 89.6271, 364.7914, 2770.1114,
  };

  if (!state->initialized) {
    const double gamma_scale = 15.0 * M_PI * spf;
    for (int i = 0; i < FREQ_SHIFT_HILBERT_STAGES; i++) {
      double gamma = gamma_scale * hilbert_gamma[i];
      state->coefs[i] = (gamma - 1.0) / (gamma + 1.0);
      state->y1[i] = 0.0;
    }
    state->phase = 0.0;
    state->initialized = 1;
  }

  double y = input;
  double cosine = 0.0;
  for (int i = 0; i < FREQ_SHIFT_HILBERT_STAGES / 2; i++) {
    double y0 = y - state->coefs[i] * state->y1[i];
    y = state->coefs[i] * y0 + state->y1[i];
    state->y1[i] = y0;
    cosine = y;
  }

  y = input;
  double sine = 0.0;
  for (int i = FREQ_SHIFT_HILBERT_STAGES / 2; i < FREQ_SHIFT_HILBERT_STAGES;
       i++) {
    double y0 = y - state->coefs[i] * state->y1[i];
    y = state->coefs[i] * y0 + state->y1[i];
    state->y1[i] = y0;
    sine = y;
  }

  double angle = state->phase + phase_offset;
  double output = cosine * cos(angle) + sine * sin(angle);
  state->phase += 2.0 * M_PI * freq * spf;
  state->phase = fmod(state->phase, 2.0 * M_PI);
  return output;
}

__attribute__((always_inline)) double
ylc_audio_rand_trig_kernel(RandTrigState *state, double spf, double lo,
                           double hi, double trig) {
  if (!state->initialized || audio_jit_rising_edge(trig, state->prev_trig)) {
    state->value = audio_jit_rng_range(&state->rng, lo, hi);
    state->initialized = 1;
  }

  state->prev_trig = trig;
  return state->value;
}

/* The stateful `rrand` audio ugen: one independent RNG per call site. */
__attribute__((always_inline)) double
ylc_audio_rand_range_kernel(RandRangeState *state, double spf, double lo,
                            double hi) {
  (void)spf;
  return audio_jit_rng_range(&state->rng, lo, hi);
}

__attribute__((always_inline)) double
ylc_audio_fold2_kernel(void *state, double spf, double value, double bound) {
  (void)state;
  (void)spf;

  double lo = -bound;
  double hi = bound;
  if (hi == lo) {
    return lo;
  }

  double range = hi - lo;
  double range2 = range + range;
  double folded = value - lo;
  folded -= range2 * floor(folded / range2);
  if (folded >= range) {
    folded = range2 - folded;
  }
  return folded + lo;
}

__attribute__((always_inline)) double
ylc_audio_phasor_retrig_kernel(PhasorState *state, double spf, double freq,
                               double trig) {
  double phase = state->phase;
  state->phase = phase_remainder(state->phase + freq * spf);
  if (trig) {
    state->phase = 0.;
  }
  return phase;
}

__attribute__((always_inline)) double
ylc_audio_trig_once_kernel(TrigOnceState *state, double spf, double freq) {
  if (state->fired) {
    return 0.0;
  }
  state->fired = 1;
  return 1.0;
}

__attribute__((always_inline)) double
ylc_audio_trig_kernel(TrigState *state, double spf, double freq) {
  double phase = state->phase;
  double step = freq * spf;
  double advanced = phase + step;
  double wrapped = step >= 0.0 ? advanced >= 1.0 : advanced < 0.0;
  double out = (!state->initialized || wrapped) ? 1.0 : 0.0;

  state->phase = audio_jit_wrap_index(advanced, 1.);
  state->initialized = 1;
  return out;
}

__attribute__((always_inline)) double
ylc_audio_trig_retrig_kernel(TrigState *state, double spf, double freq,
                             double retrig) {
  double phase = state->phase;
  double step = freq * spf;
  double advanced = phase + step;
  double wrapped = step >= 0.0 ? advanced >= 1.0 : advanced < 0.0;
  double out = (!state->initialized || wrapped) ? 1.0 : 0.0;

  state->phase = audio_jit_wrap_index(advanced, 1.);
  if (retrig) {
    state->phase = 0.;
    out = 1.;
  }
  state->initialized = 1;
  return out;
}

__attribute__((always_inline)) double
ylc_audio_changed_kernel(ChangedState *state, double spf, double input) {
  (void)spf;
  double out = state->seen && input != state->prev ? 1.0 : 0.0;
  state->prev = input;
  state->seen = 1;
  return out;
}

__attribute__((always_inline)) double
ylc_audio_change_up_kernel(ChangeUpState *state, double spf, double input) {
  (void)spf;
  double out = state->seen && state->prev == 0.0 && input > 0.0 ? 1.0 : 0.0;
  state->prev = input;
  state->seen = 1;
  return out;
}

static inline double audio_jit_tabread_core(int32_t size, int32_t offset,
                                            double *raw_data, double phase,
                                            int phase_is_normalized) {
  double *data = audio_jit_array_data(offset, raw_data);
  int32_t len = size;
  if (!data || len <= 0 || !isfinite(phase)) {
    return 0.0;
  }

  double len_f = (double)len;
  double index = phase_is_normalized ? phase * len_f : phase;
  double wrapped = audio_jit_wrap_index(index, len_f);
  if (wrapped < 0.0) {
    wrapped += len_f;
  }
  if (wrapped >= len_f) {
    wrapped = 0.0;
  }

  int32_t i0 = (int32_t)wrapped;
  double frac = wrapped - i0;
  int32_t i1 = i0 + 1;
  if (i1 >= len) {
    i1 = 0;
  }

  return audio_jit_lerp(data[i0], data[i1], frac);
}

__attribute__((always_inline)) double
ylc_audio_resonator_bank_kernel(ResonatorState *state, double spf,
                                int32_t freq_count, int32_t freq_offset,
                                double *freqs, int32_t ring_count,
                                int32_t ring_offset, double *rings,
                                double input) {
  freqs = audio_jit_array_data(freq_offset, freqs);
  rings = audio_jit_array_data(ring_offset, rings);
  if (!freqs || !rings) {
    return 0.;
  }

  int32_t count = freq_count < ring_count ? freq_count : ring_count;
  double sum = 0.;
  for (int32_t i = 0; i < count; i++) {
    ResonatorState *mode = state + i;
    double freq = freqs[i], ring = rings[i];
    if (!(freq > 0. && freq * spf < 0.5 && ring > 0. && isfinite(ring))) {
      mode->z1 = mode->z2 = 0.;
      continue;
    }

    if (freq != mode->freq || ring != mode->ring || spf != mode->spf) {
      const double decay_60_db = 0.001;
      double radius = fmin(pow(decay_60_db, spf / ring), 1. - DBL_EPSILON);
      mode->feedback = 2. * radius * cos(2. * M_PI * freq * spf);
      mode->radius_sq = radius * radius;
      mode->freq = freq;
      mode->ring = ring;
      mode->spf = spf;
    }

    // Zeros at DC and Nyquist give each mode the same input scaling.
    double y = input + mode->feedback * mode->z1 - mode->radius_sq * mode->z2;
    sum += 0.5 * (y - mode->z2);
    mode->z2 = mode->z1;
    mode->z1 = y;
  }
  return sum;
}

__attribute__((always_inline)) double
ylc_audio_cheby_kernel(void *state, double spf, int32_t size, int32_t offset,
                       double *weights, double input) {
  (void)state;
  (void)spf;
  weights = audio_jit_array_data(offset, weights);
  if (!weights || size <= 0 || !isfinite(input)) {
    return 0.0;
  }

  // Clamp before Clenshaw evaluation to avoid exponential growth outside ±1.
  double x = fmax(-1.0, fmin(1.0, input));
  double b1 = 0.0, b2 = 0.0;
  for (int32_t i = size - 1; i >= 0; --i) {
    double b = weights[i] + 2.0 * x * b1 - b2;
    b2 = b1;
    b1 = b;
  }
  return x * b1 - b2;
}

__attribute__((always_inline)) double
ylc_audio_shaper_kernel(void *state, double spf, int32_t size, int32_t offset,
                        double *data, double input) {
  (void)state;
  (void)spf;
  data = audio_jit_array_data(offset, data);
  if (!data || size <= 0 || !isfinite(input)) {
    return 0.0;
  }

  // A transfer curve holds its endpoints instead of wrapping like an oscillator.
  int32_t last = size - 1;
  double index = (input + 1.0) * (0.5 * last);
  if (index <= 0.0) {
    return data[0];
  }
  if (index >= last) {
    return data[last];
  }

  int32_t i = (int32_t)index;
  return audio_jit_lerp(data[i], data[i + 1], index - i);
}

typedef enum { TABLE_CURVE, TABLE_PERIODIC } TableMode;

static inline double read_bank_table(TableMode mode, int32_t length,
                                     double *data, double x) {
  if (mode == TABLE_PERIODIC) {
    return audio_jit_tabread_core(length, 0, data, x, 1);
  }
  return ylc_audio_shaper_kernel(NULL, 0., length, 0, data, x);
}

static inline double sweep_table(int32_t size, int32_t offset, double *data,
                                 double count, double position, double x,
                                 TableMode mode) {
  data = audio_jit_array_data(offset, data);
  if (!data || !(count >= 1. && count <= size) || count != (int32_t)count ||
      size % (int32_t)count || !isfinite(position) || !isfinite(x)) {
    return 0.;
  }

  // Interpolate at the same coordinate in both tables, including the wrap.
  int32_t length = size / (int32_t)count;
  double index = fmin(1., fmax(0., position)) * (count - 1.);
  int32_t first = (int32_t)index;
  double *a = data + first * length;
  double blend = index - first;
  double left = read_bank_table(mode, length, a, x);
  if (blend == 0.) {
    return left;
  }
  double right = read_bank_table(mode, length, a + length, x);
  return audio_jit_lerp(left, right, blend);
}

__attribute__((always_inline)) double
ylc_audio_shaper_sweep(void *state, double spf, int32_t size, int32_t offset,
                       double *data, double count, double position, double x) {
  return sweep_table(size, offset, data, count, position, x, TABLE_CURVE);
}

__attribute__((always_inline)) double
ylc_audio_wavetable_osc(PhasorState *state, double spf, int32_t size,
                        int32_t offset, double *data, double count,
                        double position, double hz) {
  if (!isfinite(hz)) {
    return 0.;
  }
  double phase = ylc_audio_phasor_kernel(state, spf, hz);
  return sweep_table(size, offset, data, count, position, phase, TABLE_PERIODIC);
}

__attribute__((always_inline)) double
ylc_audio_tabread_kernel(void *state, double spf, int32_t size, int32_t offset,
                         double *data, double phase) {
  (void)state;
  (void)spf;
  return audio_jit_tabread_core(size, offset, data, phase, 1);
}

__attribute__((always_inline)) double
ylc_audio_tabread_samp_kernel(void *state, double spf, int32_t size,
                              int32_t offset, double *data,
                              double sample_index) {
  (void)state;
  (void)spf;
  return audio_jit_tabread_core(size, offset, data, sample_index, 0);
}

__attribute__((always_inline)) double
ylc_audio_bufplay_kernel(BufplayState *state, double spf, int32_t size,
                         int32_t offset, double *buf, double rate,
                         double start_pos, double trig) {

  (void)spf;
  int rising = audio_jit_rising_edge(trig, state->prev_trig);
  double phase = rising ? start_pos : state->phase;

  double sample = audio_jit_tabread_core(size, offset, buf, phase, 1);
  double next_phase = phase_remainder(phase + rate / (double)size);
  if (next_phase < 0.0) {
    next_phase += 1.0;
  }
  state->phase = next_phase;
  state->prev_trig = trig;

  return sample;
}

/* Read registered samples without array allocation or reference counting. */
__attribute__((always_inline)) double
sf_play_kernel(BufplayState *state, double spf, void *buffer, double rate,
               double start, double trigger, int32_t output_channel) {
  const SfBufferView *view = sf_buffer_view(buffer);
  if (!view || view->frames <= 0 || view->channels < 1 ||
      view->channels > SF_PLAY_CHANNELS) {
    return 0.0;
  }

  double phase =
      audio_jit_rising_edge(trigger, state->prev_trig) ? start : state->phase;
  double position = audio_jit_wrap_index(phase * view->frames, view->frames);
  int first = (int)position;
  int second = first + 1 == view->frames ? 0 : first + 1;
  double sample = 0.0;
  /* Mix for SF.play; select one channel for each SF.play2 output lane. */
  int first_channel =
      output_channel == SF_PLAY_MIX ? 0 : output_channel % view->channels;
  int channel_count = output_channel == SF_PLAY_MIX ? view->channels : 1;
  for (int channel = first_channel; channel < first_channel + channel_count;
       channel++) {
    sample += audio_jit_lerp(view->data[first * view->channels + channel],
                             view->data[second * view->channels + channel],
                             position - first);
  }

  state->phase = audio_jit_wrap_index(
      phase + view->samplerate * spf * rate / view->frames, 1.0);
  state->prev_trig = trigger;
  return sample / channel_count;
}

static inline double sf_loop_read(const SfBufferView *view, double phase,
                                  double first_phase, double end_phase,
                                  double fade, int32_t output_channel) {
  double position = audio_jit_wrap_index(phase * view->frames, view->frames);
  int first = (int)position;
  int second = first + 1 == view->frames ? 0 : first + 1;
  double second_phase = (first + 1.) / view->frames;
  if (phase >= first_phase &&
      ((phase < end_phase && second_phase >= end_phase) ||
       second_phase >= 1.)) {
    second = fade > 0. && phase < end_phase
                 ? first
                 : (int)floor(first_phase * view->frames) % view->frames;
  }

  double sample = 0.;
  int first_channel =
      output_channel == SF_PLAY_MIX ? 0 : output_channel % view->channels;
  int channel_count = output_channel == SF_PLAY_MIX ? view->channels : 1;
  for (int channel = first_channel; channel < first_channel + channel_count;
       channel++) {
    sample += audio_jit_lerp(view->data[first * view->channels + channel],
                             view->data[second * view->channels + channel],
                             position - first);
  }

  return sample / channel_count;
}

/* Loop start is normalized; duration selects source-audio seconds. */
__attribute__((always_inline)) double
sf_play_loop_xfade_kernel(BufplayState *state, double spf, void *buffer,
                          double rate, double start, double loop_start,
                          double loop_duration, double crossfade,
                          double trigger, int32_t output_channel) {
  const SfBufferView *view = sf_buffer_view(buffer);
  if (!state || !view || view->frames <= 0 || view->channels < 1 ||
      view->channels > SF_PLAY_CHANNELS || view->samplerate <= 0 ||
      !isfinite(rate) || !isfinite(start) || !isfinite(loop_start) ||
      !isfinite(loop_duration) || !isfinite(crossfade)) {
    return 0.0;
  }

  double first_phase = audio_jit_clamp(loop_start, 0., 1.);
  double loop_size = audio_jit_clamp(
      loop_duration * view->samplerate / view->frames, 0., 1. - first_phase);
  if (loop_size <= 0.) {
    return 0.0;
  }
  double end_phase = first_phase + loop_size;

  int rising = audio_jit_rising_edge(trigger, state->prev_trig);
  double phase = rising ? audio_jit_clamp(start, 0., 1.) : state->phase;
  if (rate >= 0. && phase >= 1.) {
    phase = first_phase;
  } else if (rate < 0. && phase < first_phase) {
    phase = fmax(first_phase, end_phase - 1. / view->frames);
  }

  // Overlap the tail and head, then skip the part already played.
  double fade = audio_jit_clamp(crossfade * view->samplerate / view->frames, 0.,
                                loop_size / 2.);
  double period = loop_size - fade;
  double sample =
      sf_loop_read(view, phase, first_phase, end_phase, fade, output_channel);
  if (fade > 0. && phase >= first_phase && phase < end_phase) {
    double distance = rate < 0. ? phase - first_phase : end_phase - phase;
    if (distance < fade) {
      double other = rate < 0. ? phase + period : phase - period;
      double incoming = sf_loop_read(view, other, first_phase, end_phase, fade,
                                     output_channel);
      sample = audio_jit_lerp(sample, incoming, 1. - distance / fade);
    }
  }

  // Tail auditions enter the loop without skipping its head.
  double wrap_end = phase >= end_phase ? 1. : end_phase;
  double next = phase + view->samplerate * spf * rate / view->frames;
  if (rate >= 0. && next >= wrap_end) {
    next = first_phase + (phase >= end_phase ? 0. : fade) +
           audio_jit_wrap_index(next - wrap_end, period);
  } else if (rate < 0. && next < first_phase) {
    next = first_phase + audio_jit_wrap_index(next - first_phase, period);
  }
  state->phase = next;
  state->prev_trig = trigger;
  return sample;
}

__attribute__((always_inline)) double
sf_play_loop_kernel(BufplayState *state, double spf, void *buffer, double rate,
                    double start, double loop_start, double loop_duration,
                    double trigger, int32_t output_channel) {
  return sf_play_loop_xfade_kernel(state, spf, buffer, rate, start, loop_start,
                                   loop_duration, 0., trigger, output_channel);
}

__attribute__((always_inline)) double
ylc_audio_mbufplay_kernel(BufplayState *state, double spf, int32_t channels,
                          int32_t channel, int32_t size, int32_t offset,
                          double *data, double rate, double start_pos,
                          double trig) {
  if (!state || !data || channels <= 0 || channel < 0 || channel >= channels ||
      size < channels) {
    return 0.0;
  }

  int32_t frames = size / channels;
  int rising = audio_jit_rising_edge(trig, state->prev_trig);
  double phase = rising ? start_pos : state->phase;
  double frame = audio_jit_wrap_index(phase * (double)frames, (double)frames);
  int32_t frame0 = (int32_t)frame;
  int32_t frame1 = frame0 + 1;
  if (frame1 >= frames) {
    frame1 = 0;
  }

  double frac = frame - (double)frame0;
  double *base = data + offset;
  double sample0 = base[frame0 * channels + channel];
  double sample1 = base[frame1 * channels + channel];
  double sample = audio_jit_lerp(sample0, sample1, frac);

  double next_phase = phase_remainder(phase + rate / (double)frames);
  if (next_phase < 0.0) {
    next_phase += 1.0;
  }
  state->phase = next_phase;
  state->prev_trig = trig;
  (void)spf;
  return sample;
}

static inline double audio_jit_clamp_feedback(double value) {
  if (!isfinite(value)) {
    return 0.0;
  }
  if (value > 0.999) {
    return 0.999;
  }
  if (value < -0.999) {
    return -0.999;
  }
  return value;
}

static inline int32_t audio_jit_wrap_delay_index(int32_t index, int32_t size) {
  index %= size;
  return index < 0 ? index + size : index;
}

static inline double audio_jit_delay_line_read(DelayLineState *state,
                                               int32_t max_samples,
                                               double delay_secs, double spf) {
  if (!state || max_samples <= 1 || spf <= 0.0 || !isfinite(spf)) {
    return 0.0;
  }

  if (state->size != max_samples) {
    state->size = max_samples;
    state->write_pos = 0;
  }
  if (state->write_pos < 0 || state->write_pos >= state->size) {
    state->write_pos = 0;
  }

  double delay_samples = isfinite(delay_secs) ? delay_secs / spf : 1.0;
  if (delay_samples < 1.0) {
    delay_samples = 1.0;
  }
  if (delay_samples >= (double)state->size) {
    delay_samples = (double)(state->size - 1);
  }

  int32_t delay_i = (int32_t)delay_samples;
  double frac = delay_samples - (double)delay_i;
  int32_t read0 =
      audio_jit_wrap_delay_index(state->write_pos - delay_i, state->size);
  int32_t read1 = audio_jit_wrap_delay_index(read0 - 1, state->size);

  return audio_jit_lerp(state->storage[read0], state->storage[read1], frac);
}

static inline void audio_jit_delay_line_write(DelayLineState *state,
                                              double value) {
  state->storage[state->write_pos] = value;
  state->write_pos++;
  if (state->write_pos >= state->size) {
    state->write_pos = 0;
  }
}

__attribute__((always_inline)) double
ylc_audio_comb_kernel(DelayLineState *state, double spf, int32_t max_samples,
                      double delay_secs, double feedback, double input) {
  if (!state || max_samples <= 1) {
    return input;
  }

  double delayed =
      audio_jit_delay_line_read(state, max_samples, delay_secs, spf);
  double fb = audio_jit_clamp_feedback(feedback);
  double out = input + (fb * delayed);
  audio_jit_delay_line_write(state, out);
  return out;
}

__attribute__((always_inline)) double
ylc_audio_delay_kernel(DelayLineState *state, double spf, int32_t max_samples,
                       double delay_secs, double feedback, double input) {
  (void)feedback;
  if (!state || max_samples <= 1) {
    return input;
  }

  double delayed =
      audio_jit_delay_line_read(state, max_samples, delay_secs, spf);
  audio_jit_delay_line_write(state, input);
  return delayed;
}

__attribute__((always_inline)) double
ylc_audio_dl_allpass_kernel(DelayLineState *state, double spf,
                            int32_t max_samples, double delay_secs,
                            double feedback, double input) {
  if (!state || max_samples <= 1) {
    return input;
  }

  double delayed =
      audio_jit_delay_line_read(state, max_samples, delay_secs, spf);
  double g = audio_jit_clamp_feedback(feedback);
  double out = delayed - (g * input);
  audio_jit_delay_line_write(state, input + (g * out));
  return out;
}

/* Four staggered, linearly interpolated read heads preserve time while
   changing their read slopes to shift pitch. */
__attribute__((always_inline)) double
ylc_audio_pitchshift_kernel(PitchShiftState *state, double spf,
                            int32_t max_samples, double window, double ratio,
                            double pitch_dispersion, double time_dispersion,
                            double input) {
  const double min_window = 3.0 * spf;
  if (!state || max_samples < 8 || spf <= 0.0 || !isfinite(spf)) {
    return input;
  }

  if (!isfinite(window) || window < min_window) {
    window = min_window;
  }

  int32_t framesize = (int32_t)(window / spf) + 2;
  framesize &= ~3;
  if (framesize < 4) {
    framesize = 4;
  }

  if (state->size == 0) {
    state->size = max_samples;
    state->mask = max_samples - 1;
    state->write_pos = 0;
    state->stage = 3;
    state->counter = framesize >> 2;
    state->framesize = framesize;
    state->slope = 2.0 / (double)framesize;
    state->ramp[0] = 0.5;
    state->ramp[1] = 1.0;
    state->ramp[2] = 0.5;
    state->ramp[3] = 0.0;
    state->ramp_slope[0] = -state->slope;
    state->ramp_slope[1] = -state->slope;
    state->ramp_slope[2] = state->slope;
    state->ramp_slope[3] = state->slope;
    state->read_pos[0] = state->read_pos[1] = state->read_pos[2] =
        state->read_pos[3] = 2.0;
    state->read_slope[0] = state->read_slope[1] = state->read_slope[2] =
        state->read_slope[3] = 1.0;
  }

  if (state->framesize != (double)framesize) {
    state->framesize = framesize;
    state->slope = 2.0 / (double)framesize;
  }

  if (state->counter <= 0) {
    double dispersed_ratio = isfinite(ratio) ? ratio : 1.0;
    if (isfinite(pitch_dispersion)) {
      dispersed_ratio +=
          pitch_dispersion * audio_jit_rng_range(&state->rng, -1.0, 1.0);
    }
    dispersed_ratio = audio_jit_clamp(dispersed_ratio, 0.0, 4.0);
    double ratio_delta = dispersed_ratio - 1.0;
    double start =
        ratio_delta < 0.0 ? 2.0 : state->framesize * ratio_delta + 2.0;
    double dispersion =
        isfinite(time_dispersion)
            ? audio_jit_clamp(time_dispersion, 0.0, window) / spf
            : 0.0;
    start += dispersion * audio_jit_rng_range(&state->rng, 0.0, 1.0);

    state->counter = framesize >> 2;
    state->stage = (state->stage + 1) & 3;
    int stage = state->stage;
    state->read_slope[stage] = -ratio_delta;
    state->read_pos[stage] = start;
    state->ramp[stage] = 0.0;
    state->ramp_slope[stage] = state->slope;
    state->ramp_slope[(stage + 2) & 3] = -state->slope;
  }

  state->counter--;
  state->write_pos = (state->write_pos + 1) & state->mask;
  double output = 0.0;
  for (int i = 0; i < 4; i++) {
    state->read_pos[i] += state->read_slope[i];
    int32_t sample = (int32_t)state->read_pos[i];
    double frac = state->read_pos[i] - (double)sample;
    int32_t read = (state->write_pos - sample) & state->mask;
    int32_t previous = (read - 1) & state->mask;
    output +=
        audio_jit_lerp(state->storage[read], state->storage[previous], frac) *
        state->ramp[i];
    state->ramp[i] += state->ramp_slope[i];
  }

  state->storage[state->write_pos] = input;
  return output * 0.5;
}

/* Fontana's digital Moog VCF: four cascaded one-pole sections inside a
   feedback loop, with coefficients recomputed when cutoff changes. */
__attribute__((always_inline)) double
ylc_audio_moogff_kernel(MoogFFState *state, double spf, double freq,
                        double gain, double reset, double input) {
  if (!state || spf <= 0.0 || !isfinite(spf)) {
    return input;
  }

  if (!isfinite(freq)) {
    freq = 0.0;
  }
  if (state->freq != freq) {
    double wc = 2.0 * tan(M_PI * freq * spf);
    if (!isfinite(wc) || wc < 0.0) {
      wc = 0.0;
    }
    state->b0 = wc / (wc + 2.0);
    state->a1 = (wc - 2.0) / (wc + 2.0);
    state->freq = freq;
  }

  if (reset > 0.0) {
    state->s1 = 0.0;
    state->s2 = 0.0;
    state->s3 = 0.0;
    state->s4 = 0.0;
  }

  double k = audio_jit_clamp(gain, 0.0, 4.0);
  double b0 = state->b0;
  double a1 = state->a1;
  double b0_2 = b0 * b0;
  double b0_4 = b0_2 * b0_2;
  double output = (b0_4 * input + state->s4 +
                   b0 * (state->s3 + b0 * (state->s2 + b0 * state->s1))) /
                  (1.0 + b0_4 * k);
  double u = input - k * output;

  double past = u;
  double future = b0 * past + state->s1;
  state->s1 = b0 * past - a1 * future;

  past = future;
  future = b0 * past + state->s2;
  state->s2 = b0 * past - a1 * future;

  past = future;
  future = b0 * past + state->s3;
  state->s3 = b0 * past - a1 * future;
  state->s4 = b0 * future - a1 * output;

  return isfinite(output) ? output : 0.0;
}

/* Match SuperCollider's Hasher: hash the 32-bit float representation, then
   reinterpret the result as a float in [2, 3) and shift it to [-1, 0). */
__attribute__((always_inline)) double
ylc_audio_hasher_kernel(void *unused, double spf, double input) {

  union {
    float f;
    uint32_t u;
  } value;
  value.f = (float)input;

  uint32_t hash = value.u;
  hash += ~(hash << 15);
  hash ^= hash >> 10;
  hash += hash << 3;
  hash ^= hash >> 6;
  hash += ~(hash << 11);
  hash ^= hash >> 16;

  value.u = UINT32_C(0x40000000) | (hash >> 9);
  return (double)value.f - 3.0;
}

__attribute__((always_inline)) double ylc_audio_lag_kernel(LagState *state,
                                                           double spf,
                                                           double lag_secs,
                                                           double input) {
  if (!state || !isfinite(input)) {
    return 0.0;
  }

  if (lag_secs < 0.0 || !isfinite(lag_secs)) {
    lag_secs = 0.0;
  }

  if (state->initialized == 0.0) {
    state->initialized = 1.0;
    state->y1 = input;
    state->b1 = 0.0;
    state->lag_secs = -1.0;
  }

  if (lag_secs != state->lag_secs) {
    const double log001 = -6.907755278982137;
    state->b1 = (lag_secs == 0.0 || spf <= 0.0 || !isfinite(spf))
                    ? 0.0
                    : exp(log001 * spf / lag_secs);
    state->lag_secs = lag_secs;
  }

  double y1 = input + state->b1 * (state->y1 - input);
  if (!isfinite(y1)) {
    y1 = input;
  }
  state->y1 = y1;
  return y1;
}

static inline int32_t audio_jit_array_random_index(uint64_t *rng,
                                                    int32_t size) {
  return size > 0 ? (int32_t)(audio_jit_rng_next(rng) % (uint64_t)size) : 0;
}

__attribute__((always_inline)) double
ylc_audio_arr_choose_kernel(ArrayChooseState *state, double spf, int32_t size,
                            int32_t offset, double *raw_data, double trig) {
  (void)spf;
  double *data = audio_jit_array_data(offset, raw_data);
  if (!state || !data || size <= 0) {
    return 0.0;
  }

  if (state->initialized == 0.0) {
    state->initialized = 1;
    state->value = data[audio_jit_array_random_index(&state->rng, size)];
    state->prev_trig = trig;
    return state->value;
  }

  if (audio_jit_rising_edge(trig, state->prev_trig)) {
    state->value = data[audio_jit_array_random_index(&state->rng, size)];
  }
  state->prev_trig = trig;
  return state->value;
}

__attribute__((always_inline)) double
ylc_audio_arr_seq_kernel(ArraySeqState *state, double spf, int32_t size,
                         int32_t offset, double *raw_data, double trig) {
  (void)spf;
  double *data = audio_jit_array_data(offset, raw_data);
  if (!state || !data || size <= 0) {
    return 0.0;
  }

  if (state->initialized == 0.0) {
    state->initialized = 1;
    state->value = data[0];
    state->counter = -1;
    state->prev_trig = trig;
    return state->value;
  }

  if (audio_jit_rising_edge(trig, state->prev_trig)) {
    int32_t next = state->counter + 1;
    if (next < 0 || next >= size) {
      next = 0;
    }
    state->counter = next;
    state->value = data[next];
  }
  state->prev_trig = trig;
  return state->value;
}

#define GRAIN_WINDOW_TABSIZE (1 << 9)

static double grain_win[GRAIN_WINDOW_TABSIZE] = {
#include "./grain_win.csv"
};

typedef struct GrainStateArrays {
  double *rates;
  double *phases;
  double *widths;
  double *remaining_secs;
  double *starts;
  int32_t *active;
} GrainStateArrays;

static inline GrainStateArrays
audio_jit_grain_state_arrays(GrainOscState *state, int32_t max_grains) {
  char *mem = (char *)state->storage;
  GrainStateArrays arrays = {0};

  arrays.rates = (double *)mem;
  mem += sizeof(double) * (size_t)max_grains;
  arrays.phases = (double *)mem;
  mem += sizeof(double) * (size_t)max_grains;
  arrays.widths = (double *)mem;
  mem += sizeof(double) * (size_t)max_grains;
  arrays.remaining_secs = (double *)mem;
  mem += sizeof(double) * (size_t)max_grains;
  arrays.starts = (double *)mem;
  mem += sizeof(double) * (size_t)max_grains;
  arrays.active = (int32_t *)mem;

  return arrays;
}

static inline double audio_jit_read_linear(double *data, int32_t size,
                                           double sample_index) {
  return audio_jit_tabread_core(size, 0, data, sample_index, 0);
}

static inline double audio_jit_table_read_clamped(double pos, int32_t tabsize,
                                                  double *table) {
  if (!table || tabsize <= 0 || !isfinite(pos)) {
    return 0.0;
  }
  if (tabsize == 1) {
    return table[0];
  }

  double clamped = pos;
  if (clamped < 0.0) {
    clamped = 0.0;
  } else if (clamped > 1.0) {
    clamped = 1.0;
  }

  double table_pos = clamped * (double)(tabsize - 1);
  int32_t i0 = (int32_t)table_pos;
  if (i0 >= tabsize - 1) {
    return table[tabsize - 1];
  }
  double frac = table_pos - (double)i0;
  return audio_jit_lerp(table[i0], table[i0 + 1], frac);
}

static double ylc_audio_pow2table_read(double pos, int tabsize, double *table) {
  if (!table || tabsize <= 0 || !isfinite(pos)) {
    return 0.0;
  }
  int mask = tabsize - 1;

  double env_pos = pos * (mask);
  int env_idx = (int)env_pos;
  double env_frac = env_pos - env_idx;

  // Interpolate between envelope table values
  double env_val = table[env_idx & mask] * (1.0 - env_frac) +
                   table[(env_idx + 1) & mask] * env_frac;
  return env_val;
}
__attribute__((always_inline)) double
ylc_audio_grains_kernel(GrainOscState *state, double spf, int32_t max_grains,
                        int32_t size, int32_t offset, double *data, double rate,
                        double position, double width, double trig) {
  if (!state || max_grains <= 0 || size <= 0 || !data) {
    return 0.0;
  }

  double *buf = data;
  if (!buf) {
    return 0.0;
  }

  GrainStateArrays arrays = audio_jit_grain_state_arrays(state, max_grains);
  double sample = 0.0;
  int rising = audio_jit_rising_edge(trig, state->prev_trig);
  int can_spawn = rising && state->active_grains < max_grains && width > 0.0;

  state->max_grains = max_grains;

  if (can_spawn) {
    for (int32_t i = 0; i < max_grains; i++) {
      if (arrays.active[i] == 0) {
        arrays.rates[i] = rate;
        arrays.phases[i] = 0.0;
        arrays.starts[i] = position * (double)size;
        arrays.widths[i] = width;
        arrays.remaining_secs[i] = width;
        arrays.active[i] = 1;
        state->active_grains++;
        break;
      }
    }
  }

  for (int32_t i = 0; i < max_grains; i++) {
    if (!arrays.active[i]) {
      continue;
    }

    double r = arrays.rates[i];
    double p = arrays.phases[i];
    double s = arrays.starts[i];
    double w = arrays.widths[i];
    double rem = arrays.remaining_secs[i];
    if (w <= 0.0 || rem <= 0.0 || !isfinite(w) || !isfinite(rem)) {
      arrays.active[i] = 0;
      if (state->active_grains > 0) {
        state->active_grains--;
      }
      continue;
    }

    double d_index = s + (p * (double)size);
    double grain_elapsed = 1.0 - (rem / w);
    double env_val = ylc_audio_pow2table_read(grain_elapsed,
                                              GRAIN_WINDOW_TABSIZE, grain_win);

    sample += env_val * audio_jit_read_linear(buf, size, d_index);
    arrays.phases[i] += r / (double)size;

    arrays.remaining_secs[i] -= spf;
    if (arrays.remaining_secs[i] <= 0.0) {
      arrays.active[i] = 0;
      if (state->active_grains > 0) {
        state->active_grains--;
      }
    }
  }

  state->prev_trig = trig;
  return sample;
}

__attribute__((always_inline)) double ylc_audio_grains_env_kernel(
    void *state_raw, double spf, int32_t max_grains, int32_t source_size,
    int32_t source_offset, double *source_data, int32_t envelope_size,
    int32_t envelope_offset, double *envelope_data, double rate,
    double position, double width, double trig) {
  GrainOscState *state = (GrainOscState *)state_raw;
  if (!state || max_grains <= 0 || source_size <= 0 || envelope_size <= 0 ||
      !source_data || !envelope_data) {
    return 0.0;
  }

  double *source = source_data;
  double *envelope = envelope_data;
  if (!source || !envelope) {
    return 0.0;
  }

  GrainStateArrays arrays = audio_jit_grain_state_arrays(state, max_grains);
  double sample = 0.0;
  int rising = audio_jit_rising_edge(trig, state->prev_trig);
  int can_spawn = rising && state->active_grains < max_grains && width > 0.0 &&
                  isfinite(width) && isfinite(rate) && isfinite(position);

  state->max_grains = max_grains;

  if (can_spawn) {
    for (int32_t i = 0; i < max_grains; i++) {
      if (arrays.active[i] == 0) {
        arrays.rates[i] = rate;
        arrays.phases[i] = 0.0;
        arrays.starts[i] = position * (double)source_size;
        arrays.widths[i] = width;
        arrays.remaining_secs[i] = width;
        arrays.active[i] = 1;
        state->active_grains++;
        break;
      }
    }
  }

  for (int32_t i = 0; i < max_grains; i++) {
    if (!arrays.active[i]) {
      continue;
    }

    double r = arrays.rates[i];
    double p = arrays.phases[i];
    double s = arrays.starts[i];
    double w = arrays.widths[i];
    double rem = arrays.remaining_secs[i];
    if (w <= 0.0 || rem <= 0.0 || !isfinite(w) || !isfinite(rem)) {
      arrays.active[i] = 0;
      if (state->active_grains > 0) {
        state->active_grains--;
      }
      continue;
    }

    double d_index = s + (p * (double)source_size);
    double grain_elapsed = 1.0 - (rem / w);
    double env_val =
        audio_jit_table_read_clamped(grain_elapsed, envelope_size, envelope);

    sample += env_val * audio_jit_read_linear(source, source_size, d_index);
    arrays.phases[i] += r / (double)source_size;

    arrays.remaining_secs[i] -= spf;
    if (arrays.remaining_secs[i] <= 0.0) {
      arrays.active[i] = 0;
      if (state->active_grains > 0) {
        state->active_grains--;
      }
    }
  }

  state->prev_trig = trig;
  return sample;
}

typedef enum {
  LPF,
  HPF,
  BPF,
  NOTCH,
  LOWSHELF,
  HIGHSHELF,
  PEAK,
  ALLPASS2
} BiquadKind;

// The wrapper fixes the filter kind so LLVM can discard unrelated formulas.
static inline __attribute__((always_inline)) void
biquad_update(BiquadState *s, BiquadKind kind, double spf, double freq,
              double q, double gain_db) {
  double w = 2. * M_PI * freq * spf;
  double c = cos(w);
  double alpha = sin(w) / (2. * q);
  double a0 = 1. + alpha;
  double a1 = -2. * c;
  double a2 = 1. - alpha;
  double b0, b1, b2;

  switch (kind) {
  case LPF:
    b0 = b2 = (1. - c) / 2.;
    b1 = 1. - c;
    break;
  case HPF:
    b0 = b2 = (1. + c) / 2.;
    b1 = -(1. + c);
    break;
  case BPF:
    b0 = alpha;
    b1 = 0.;
    b2 = -alpha;
    break;
  case NOTCH:
    b0 = b2 = 1.;
    b1 = a1;
    break;
  case ALLPASS2:
    b0 = a2;
    b1 = a1;
    b2 = a0;
    break;
  case PEAK: {
    double gain = pow(10., gain_db / 40.);
    b0 = 1. + alpha * gain;
    b1 = a1;
    b2 = 1. - alpha * gain;
    a0 = 1. + alpha / gain;
    a2 = 1. - alpha / gain;
    break;
  }
  case LOWSHELF:
  case HIGHSHELF: {
    double gain = pow(10., gain_db / 40.);
    double sign = kind == LOWSHELF ? 1. : -1.;
    double beta = 2. * sqrt(gain) * alpha;
    double sum = gain + 1.;
    double diff = gain - 1.;
    double num = sum - sign * diff * c;
    double den = sum + sign * diff * c;
    b0 = gain * (num + beta);
    b1 = sign * 2. * gain * (diff - sign * sum * c);
    b2 = gain * (num - beta);
    a0 = den + beta;
    a1 = -sign * 2. * (diff + sign * sum * c);
    a2 = den - beta;
    break;
  }
  }

  s->b0 = b0 / a0;
  s->b1 = b1 / a0;
  s->b2 = kind == ALLPASS2 ? 1. : b2 / a0;
  s->a1 = a1 / a0;
  s->a2 = a2 / a0;
  s->freq = freq;
  s->q = q;
  s->spf = spf;
  s->gain_db = gain_db;
}

// Reuse coefficients across blocks while tracking audio-rate modulation.
static inline __attribute__((always_inline)) double
biquad_tick(BiquadState *s, BiquadKind kind, double spf, double freq, double q,
            double gain_db, double x) {
  if (freq != s->freq || q != s->q || spf != s->spf || gain_db != s->gain_db) {
    biquad_update(s, kind, spf, freq, q, gain_db);
  }

  double y =
      s->b0 * x + s->b1 * s->x1 + s->b2 * s->x2 - s->a1 * s->y1 - s->a2 * s->y2;
  s->x2 = s->x1;
  s->x1 = x;
  s->y2 = s->y1;
  s->y1 = y;
  return y;
}

__attribute__((always_inline)) double ylc_audio_lpf_kernel(BiquadState *s,
                                                           double spf,
                                                           double freq,
                                                           double q, double x) {
  return biquad_tick(s, LPF, spf, freq, q, 0., x);
}

__attribute__((always_inline)) double ylc_audio_hpf_kernel(BiquadState *s,
                                                           double spf,
                                                           double freq,
                                                           double q, double x) {
  return biquad_tick(s, HPF, spf, freq, q, 0., x);
}

__attribute__((always_inline)) double ylc_audio_bpf_kernel(BiquadState *s,
                                                           double spf,
                                                           double freq,
                                                           double q, double x) {
  return biquad_tick(s, BPF, spf, freq, q, 0., x);
}

__attribute__((always_inline)) double
ylc_audio_notch_kernel(BiquadState *s, double spf, double freq, double q,
                       double x) {
  return biquad_tick(s, NOTCH, spf, freq, q, 0., x);
}

__attribute__((always_inline)) double
ylc_audio_lowshelf_kernel(BiquadState *s, double spf, double freq, double q,
                          double gain_db, double x) {
  return biquad_tick(s, LOWSHELF, spf, freq, q, gain_db, x);
}

__attribute__((always_inline)) double
ylc_audio_highshelf_kernel(BiquadState *s, double spf, double freq, double q,
                           double gain_db, double x) {
  return biquad_tick(s, HIGHSHELF, spf, freq, q, gain_db, x);
}

__attribute__((always_inline)) double
ylc_audio_peak_kernel(BiquadState *s, double spf, double freq, double q,
                      double gain_db, double x) {
  return biquad_tick(s, PEAK, spf, freq, q, gain_db, x);
}

__attribute__((always_inline)) double
ylc_audio_allpass2_kernel(BiquadState *s, double spf, double freq, double q,
                          double x) {
  return biquad_tick(s, ALLPASS2, spf, freq, q, 0., x);
}

__attribute__((always_inline)) double ylc_audio_decay_kernel(DecayState *state,
                                                             double spf,
                                                             double decay_time,
                                                             double trig) {
  double current =
      audio_jit_rising_edge(trig, state->prev_trig) ? 1.0 : state->value;
  // Recompute on modulation or sample-rate changes.
  if (decay_time != state->decay_time || spf != state->spf) {
    state->multiplier = decay_time > 0.0 ? exp(-spf / decay_time) : 0.0;
    state->decay_time = decay_time;
    state->spf = spf;
  }
  state->value = current * state->multiplier;
  state->prev_trig = trig;
  return current;
}

__attribute__((always_inline)) double
ylc_audio_scale_kernel(void *state, double spf, double lo, double hi,
                       double value) {
  return lo + value * (hi - lo);
}

__attribute__((always_inline)) double
ylc_audio_scale_bp_kernel(void *state, double spf, double lo, double hi,
                          double value) {
  return lo + ((value + 1.0) * 0.5) * (hi - lo);
}

__attribute__((always_inline)) _DoubleArray
ylc_audio_array_of_buf(void *node_raw) {
  Node *node = (Node *)node_raw;
  if (!node || !node->output.buf || node->output.size <= 0) {
    return (_DoubleArray){0, 0, NULL};
  }

  int layout = node->output.layout > 0 ? node->output.layout : 1;
  return (_DoubleArray){
      .size = node->output.size * layout,
      .offset = 0,
      .data = node->output.buf,
  };
}

_DoubleArray array_of_buf(void *node_raw) {
  return ylc_audio_array_of_buf(node_raw);
}

__attribute__((always_inline)) _DoubleArray
ylc_audio_array_of_buf_kernel(void *node_raw) {
  return ylc_audio_array_of_buf(node_raw);
}

__attribute__((always_inline)) int32_t ylc_audio_bufsize(void *node_raw) {
  _DoubleArray array = ylc_audio_array_of_buf(node_raw);
  return array.size;
}

int32_t bufsize(void *node_raw) { return ylc_audio_bufsize(node_raw); }

__attribute__((always_inline)) int32_t
ylc_audio_bufsize_kernel(void *node_raw) {
  return ylc_audio_bufsize(node_raw);
}

__attribute__((always_inline)) double
ylc_audio_lfnoise_kernel(LfNoiseState *state, double spf, double freq,
                         double lo, double hi) {
  double trig = ylc_audio_trig_kernel(&state->trig, spf, freq);

  if (!state->initialized) {
    state->value = audio_jit_rng_range(&state->rng, lo, hi);
    state->slope = 0.0;
    state->initialized = 1;
    return state->value;
  }

  if (trig >= 0.5) {
    double target = audio_jit_rng_range(&state->rng, lo, hi);
    state->slope = (target - state->value) * freq * spf;
  }

  double out = state->value;
  state->value = out + state->slope;
  return out;
}

__attribute__((always_inline)) double
ylc_audio_lfnoise0_kernel(LfNoise0State *state, double spf, double freq,
                          double lo, double hi) {
  double trig = ylc_audio_trig_kernel(&state->trig, spf, freq);
  if (!state->initialized || trig >= 0.5) {
    state->value = audio_jit_rng_range(&state->rng, lo, hi);
    state->initialized = 1;
  }
  return state->value;
}

__attribute__((always_inline)) double
ylc_audio_kill_on_end_kernel(KillOnEndState *state, double spf, void *node_raw,
                             double signal) {
  if (state->prev > EPSILON && signal <= EPSILON && node_raw) {
    ((Node *)node_raw)->trig_end = true;
  }
  state->prev = signal;
  return signal;
}

__attribute__((always_inline)) double
ylc_audio_adsr_kernel(AdsrState *state, double spf, double attack, double decay,
                      double sustain, double release, double trig) {
  double value = state->value;
  double phase = state->phase;
  double prev_trig = state->prev_trig;

  int rising = audio_jit_rising_edge(trig, prev_trig);
  int falling = prev_trig >= 0.5 && trig < 0.5;

  if (rising) {
    phase = 1.0;
  } else if (falling && phase == 3.0) {
    phase = 4.0;
  }

  if (phase == 1.0) {
    double rate = attack > 0.0 ? 1.0 / attack : 1e6;
    value += rate * spf;
    if (value >= 1.0) {
      value = 1.0;
      phase = 2.0;
    }
  } else if (phase == 2.0) {
    double rate = decay > 0.0 ? (1.0 - sustain) / decay : 1e6;
    value -= rate * spf;
    if (value <= sustain) {
      value = sustain;
      phase = trig >= 0.5 ? 3.0 : 4.0;
    }
  } else if (phase == 3.0) {
    value = sustain;
  } else if (phase == 4.0) {
    double rate = release > 0.0 ? 1.0 / release : 1e6;
    value -= rate * spf;
    if (value <= 0.0) {
      value = 0.0;
      phase = 0.0;
    }
  } else {
    value = 0.0;
  }

  state->value = value;
  state->phase = phase;
  state->prev_trig = trig;
  return value;
}

__attribute__((always_inline)) double
ylc_audio_asr_kernel(AsrState *state, double spf, double attack, double sustain,
                     double release, double trig) {
  double value = state->value;
  double phase = state->phase;
  int gate = trig >= 0.5;

  if (gate && (audio_jit_rising_edge(trig, state->prev_trig) || phase == 0.0 ||
               phase == 3.0)) {
    if (attack <= 0.0) {
      value = sustain;
      phase = 2.0;
    } else {
      state->slope = (sustain - value) / attack;
      phase = 1.0;
    }
  } else if (!gate && phase != 0.0 && phase != 3.0) {
    state->slope = release > 0.0 ? value / release : 1e6;
    phase = 3.0;
  }

  if (phase == 1.0) {
    value += state->slope * spf;
    if ((state->slope >= 0.0 && value >= sustain) ||
        (state->slope < 0.0 && value <= sustain)) {
      value = sustain;
      phase = gate ? 2.0 : 3.0;
      if (phase == 3.0) {
        state->slope = release > 0.0 ? value / release : 1e6;
      }
    }
  } else if (phase == 2.0) {
    value = sustain;
  } else if (phase == 3.0) {
    value -= state->slope * spf;
    if (value <= 0.0) {
      value = 0.0;
      phase = 0.0;
    }
  } else {
    value = 0.0;
  }

  state->value = value;
  state->phase = phase;
  state->prev_trig = trig;
  return value;
}

__attribute__((always_inline)) double
ylc_audio_adsr_array_kernel(AdsrState *state, double spf, int32_t size,
                            int32_t offset, double *data, double trig) {
  double *values = audio_jit_array_data(offset, data);
  if (!values || size < 4) {
    return ylc_audio_adsr_kernel(state, spf, 0.0, 0.0, 0.0, 0.0, trig);
  }

  return ylc_audio_adsr_kernel(state, spf, values[0], values[1], values[2],
                               values[3], trig);
}

__attribute__((always_inline)) double
ylc_audio_adshr_kernel(AdshrState *state, double spf, double attack,
                       double decay, double sustain, double hold,
                       double release, double attack_curve, double decay_curve,
                       double release_curve, double trig) {
  /* The trigger starts one timed envelope, like array_env. */
  if (audio_jit_rising_edge(trig, state->prev_trig)) {
    state->value = 0.0;
    state->phase_time = 0.0;
    state->phase = ADSHR_ATTACK;
  }

  double out = state->value;
  double duration = 0.0;
  double start = 0.0;
  double target = 0.0;
  double curve = 0.0;

  if (state->phase == ADSHR_ATTACK) {
    duration = attack;
    start = 0.0;
    target = 1.0;
    curve = attack_curve;
  } else if (state->phase == ADSHR_DECAY) {
    duration = decay;
    start = 1.0;
    target = sustain;
    curve = decay_curve;
  } else if (state->phase == ADSHR_HOLD) {
    start = sustain;
    target = sustain;
    duration = hold;
  } else if (state->phase == ADSHR_RELEASE) {
    duration = release;
    start = state->release_start;
    target = 0.0;
    curve = release_curve;
  } else {
    state->value = 0.0;
    state->prev_trig = trig;
    return 0.0;
  }

  if (duration > 0.0) {
    double norm = state->phase_time / duration;
    out = audio_jit_curve_interp(norm, start, target, curve);
    state->value = out;
    state->phase_time += spf;
    if (state->phase_time < duration) {
      state->prev_trig = trig;
      return out;
    }
  } else {
    out = target;
    state->value = out;
  }

  if (state->phase == ADSHR_ATTACK) {
    state->phase = ADSHR_DECAY;
  } else if (state->phase == ADSHR_DECAY) {
    state->phase = ADSHR_HOLD;
  } else if (state->phase == ADSHR_HOLD) {
    state->release_start = sustain;
    state->phase = ADSHR_RELEASE;
  } else {
    state->phase = ADSHR_INACTIVE;
    state->value = 0.0;
  }
  state->phase_time = 0.0;

  state->prev_trig = trig;
  return out;
}

__attribute__((always_inline)) double
ylc_audio_array_env_kernel(ArrayEnvState *state, double spf, int32_t size,
                           int32_t offset, double *data, double time_scale,
                           double trig) {
  double *values = audio_jit_array_data(offset, data);
  int32_t segments = audio_jit_array_env_segment_count(size);
  if (!state || !values || segments <= 0 || ((size - 1) % 3) != 0) {
    if (state) {
      state->prev_trig = trig;
      state->active = 0;
    }
    return 0.0;
  }

  if (audio_jit_rising_edge(trig, state->prev_trig)) {
    state->active = 1;
    audio_jit_array_env_set_segment(state, 0, size, values);
  }

  double out = 0.0;
  if (state->active) {
    double duration = state->time > 0.0 ? state->time : 0.0;
    double norm_phase = duration > 0.0 ? state->phase / duration : 1.0;
    out = audio_jit_curve_interp(norm_phase, state->start, state->target,
                                 state->curve);

    double scale = time_scale > 0.0 ? time_scale : 1.0;
    state->phase += spf / scale;

    while (state->active && state->phase >= duration) {
      state->current_segment++;
      if (state->current_segment >= segments) {
        state->active = 0;
        out = state->target;
        break;
      }
      audio_jit_array_env_set_segment(state, state->current_segment, size,
                                      values);
      duration = state->time > 0.0 ? state->time : 0.0;
      if (duration > 0.0) {
        break;
      }
    }
  }

  state->prev_trig = trig;
  return out;
}

static inline int audio_jit_list_env_next(ListEnvState *state,
                                          ArrayEnvState *env) {
  const ListEnvNode *node = state->next;
  if (!node) {
    return 0;
  }

  if (!state->ready) {
    state->start = node->data;
    state->ready = 1;
    node = node->next;
  }
  if (!node) {
    return 0;
  }

  env->phase = 0.0;
  env->start = state->start.value;
  env->target = node->data.value;
  env->time = node->data.time - state->start.time;
  env->curve = state->start.curve;
  state->start = node->data;
  state->next = node->next;
  return 1;
}

__attribute__((always_inline)) double
ylc_audio_list_env_kernel(ListEnvState *state, double spf,
                          const ListEnvNode *list, double time_scale,
                          double trig) {
  if (!state || !list) {
    return 0.0;
  }

  if (audio_jit_rising_edge(trig, state->env.prev_trig)) {
    state->next = list;
    state->ready = 0;
    state->env.active = audio_jit_list_env_next(state, &state->env);
  }

  double out = 0.0;
  if (state->env.active) {
    double duration = state->env.time > 0.0 ? state->env.time : 0.0;
    double norm_phase = duration > 0.0 ? state->env.phase / duration : 1.0;
    out = audio_jit_curve_interp(norm_phase, state->env.start,
                                 state->env.target, state->env.curve);

    double scale = time_scale > 0.0 ? time_scale : 1.0;
    state->env.phase += spf / scale;
    while (state->env.active && state->env.phase >= duration) {
      if (!audio_jit_list_env_next(state, &state->env)) {
        state->env.active = 0;
        break;
      }
      duration = state->env.time > 0.0 ? state->env.time : 0.0;
      if (duration > 0.0) {
        break;
      }
    }
  }

  state->env.prev_trig = trig;
  return out;
}

__attribute__((always_inline)) double
ylc_audio_gated_array_env_kernel(ArrayEnvState *state, double spf, int32_t size,
                                 int32_t offset, double *data, double gate) {
  double *values = audio_jit_array_data(offset, data);
  int32_t segments = audio_jit_array_env_segment_count(size);
  if (!state || !values || segments <= 0 || ((size - 1) % 3) != 0) {
    if (state) {
      state->prev_trig = gate;
      state->active = 0;
      state->sustaining = 0;
    }
    return 0.0;
  }

  int rising = audio_jit_rising_edge(gate, state->prev_trig);
  int falling = state->prev_trig >= 0.5 && gate < 0.5;
  int release_segment = segments - 1;
  int sustain_point = segments - 1;

  if (rising) {
    state->active = 1;
    state->sustaining = 0;
    audio_jit_array_env_set_segment(state, 0, size, values);
  } else if (falling && state->active && state->current_segment < segments) {
    double current = state->sustaining
                         ? values[sustain_point * 3]
                         : audio_jit_array_env_current_value(state);
    audio_jit_array_env_set_custom_segment(
        state, release_segment, current, values[segments * 3],
        values[release_segment * 3 + 1], values[release_segment * 3 + 2]);
    state->sustaining = 0;
  }

  double out = 0.0;
  if (state->active) {
    if (state->sustaining) {
      out = values[sustain_point * 3];
    } else {
      out = audio_jit_array_env_current_value(state);
      state->phase += spf;

      while (state->active && !state->sustaining &&
             state->phase >= (state->time > 0.0 ? state->time : 0.0)) {
        state->current_segment++;
        if (state->current_segment >= segments) {
          state->active = 0;
          out = state->target;
          break;
        }

        if (state->current_segment == release_segment && gate >= 0.5 &&
            segments > 1) {
          state->sustaining = 1;
          out = values[sustain_point * 3];
          break;
        }

        audio_jit_array_env_set_segment(state, state->current_segment, size,
                                        values);
        if (state->time > 0.0) {
          break;
        }
      }
    }
  }

  state->prev_trig = gate;
  return out;
}

__attribute__((always_inline)) double ylc_audio_rect_kernel(RectState *state,
                                                            double spf,
                                                            double duration,
                                                            double trig) {
  if (audio_jit_rising_edge(trig, state->prev_trig)) {
    state->remaining = duration > 0.0 ? duration : 0.0;
  }

  double out = state->remaining > 0.0 ? 1.0 : 0.0;
  if (state->remaining > 0.0) {
    state->remaining -= spf;
    if (state->remaining < 0.0) {
      state->remaining = 0.0;
    }
  }

  state->prev_trig = trig;
  return out;
}

__attribute__((always_inline)) double
ylc_audio_sah_kernel(SahState *state, double spf, double sig, double trig) {
  (void)spf;

  if (audio_jit_rising_edge(trig, state->prev_trig)) {
    state->value = sig;
  }

  if (!state->initialized) {
    state->value = sig;
  }

  state->prev_trig = trig;
  state->initialized = 1;
  return state->value;
}

/* disperser: a cascade of identical 2nd-order allpass sections, all tuned to a
   single cutoff frequency, modeled on the Kilohearts Disperser ("a stack of
   all-pass filters tuned to cause frequency dependent delay").

   Per-sample args:
     freq   - cutoff / center frequency in Hz (clamped to [1, Nyquist])
     amount - normalized [0,1] controlling the allpass order: the number of
              active stages is n = round(amount * DISPERSER_MAX_STAGES).
              amount <= 0 bypasses the input unchanged.
     pinch  - normalized [0,1] controlling the Q of every section. The mapping
              is inverted so that higher pinch is more "chirpy" (low Q, broad
              delay); lower pinch concentrates the group delay around the
              cutoff. Mapped to Q = 0.5 * 100^(1-pinch) (0.5 .. 50).
     input  - signal sample.

   All sections share one set of coefficients, recomputed per sample so freq
   and pinch may be audio-rate. Each section is the RBJ 2nd-order allpass:
       y = a2*x + a1*x1 + x2 - a1*y1 - a2*y2
   with a1 = -2*cos(w0)/(1+alpha), a2 = (1-alpha)/(1+alpha),
   alpha = sin(w0)/(2Q), w0 = 2*pi*freq*spf. Cascading N identical sections
   multiplies the single-section group delay (which peaks at the cutoff),
   concentrating delay there and smearing transients across time without
   changing gain. */
__attribute__((always_inline)) double
ylc_audio_disperser_kernel(DisperserState *state, double spf, double freq,
                           double amount, double pinch, double input) {
  if (!state || spf <= 0.0 || !isfinite(spf)) {
    return input;
  }

  double a = amount;
  if (!isfinite(a) || a < 0.0) {
    a = 0.0;
  } else if (a > 1.0) {
    a = 1.0;
  }
  int n = (int)(a * (double)DISPERSER_MAX_STAGES + 0.5);
  if (n <= 0) {
    return input;
  }
  if (n > DISPERSER_MAX_STAGES) {
    n = DISPERSER_MAX_STAGES;
  }

  double f = freq;
  if (!isfinite(f) || f < 1.0) {
    f = 1.0;
  }
  double nyq = 0.5 / spf;
  if (f > nyq) {
    f = nyq;
  }

  double p = pinch;
  if (!isfinite(p) || p < 0.0) {
    p = 0.0;
  } else if (p > 1.0) {
    p = 1.0;
  }

  // All active stages share one tuning, independent of the stage count.
  if (state->freq != f || state->pinch != p || state->spf != spf) {
    double q = 0.5 * pow(100.0, 1.0 - p);
    double w0 = fmin(2.0 * M_PI * f * spf, M_PI);
    double alpha = sin(w0) / (2.0 * q);
    double a0 = 1.0 + alpha;
    state->a1 = -2.0 * cos(w0) / a0;
    state->a2 = (1.0 - alpha) / a0;
    state->freq = f;
    state->pinch = p;
    state->spf = spf;
  }

  double a1 = state->a1;
  double a2 = state->a2;
  double x = input;
  for (int i = 0; i < n; i++) {
    double x1 = state->x1[i];
    double x2 = state->x2[i];
    double y1 = state->y1[i];
    double y2 = state->y2[i];
    double y = a2 * x + a1 * x1 + x2 - a1 * y1 - a2 * y2;
    state->x2[i] = x1;
    state->x1[i] = x;
    state->y2[i] = y1;
    state->y1[i] = y;
    x = y;
  }
  return x;
}

/* glue compressor: an SSL-bus-style "glue" compressor.

   Detection is RMS (one-pole, ~10 ms integration) so it follows the program
   material rather than single peaks, and the gain computer is a classic
   soft-knee curve in the dB domain.

   The glue character comes from two parallel attack/release ballistics
   applied to the gain reduction: a fast pair (attack/4, release/4) and a
   slow pair (attack*4, release*4), combined with max(). A brief transient is
   caught by the fast path, which recovers quickly; sustained material
   engages the slow path, which releases gradually -- the program-dependent
   "breathing" of a bus compressor.

   Per-sample args (all may be audio-rate / multi-lane):
     thresh  - threshold in dB
     ratio   - compression ratio (1 = no compression)
     attack  - attack time in seconds
     release - release time in seconds
     knee    - soft-knee width in dB
     makeup  - output gain in dB
     input   - signal sample. */
__attribute__((always_inline)) double
ylc_audio_glue_kernel(GlueCompState *state, double spf, double thresh,
                      double ratio, double attack, double release, double knee,
                      double makeup, double input) {
  if (!state || spf <= 0.0 || !isfinite(spf)) {
    return input;
  }

  double x = isfinite(input) ? input : 0.0;

  /* --- RMS detector (one-pole in the squared domain) --- */
  const double det_tc = 0.010; /* 10 ms detector integration */
  double det_coef = 1.0 - exp(-spf / det_tc);
  state->rms += (x * x - state->rms) * det_coef;
  if (!isfinite(state->rms) || state->rms < 1e-24) {
    state->rms = 1e-24;
  }
  double det_db = 10.0 * log10(state->rms);

  /* --- soft-knee gain computer (dB domain) --- */
  double r = ratio;
  if (!isfinite(r) || r < 1.0) {
    r = 1.0;
  }
  double slope = 1.0 - (1.0 / r);
  double kw = knee;
  if (!isfinite(kw) || kw < 0.0) {
    kw = 0.0;
  }
  double over = det_db - thresh;
  double gr = 0.0; /* target gain reduction in dB, <= 0 */
  if (over <= -0.5 * kw) {
    gr = 0.0;
  } else if (over >= 0.5 * kw) {
    gr = -(slope * over);
  } else {
    double t = over + 0.5 * kw;
    gr = -(slope * t * t / (2.0 * kw));
  }

  /* --- dual ballistics: fast and slow envelopes, combined with max --- */
  double atk = isfinite(attack) && attack > 0.0 ? attack : 0.0;
  double rel = isfinite(release) && release > 0.0 ? release : 0.0;
  double a_fast = atk > 0.0 ? 1.0 - exp(-spf / (atk * 0.25)) : 1.0;
  double r_fast = rel > 0.0 ? 1.0 - exp(-spf / (rel * 0.25)) : 1.0;
  double a_slow = atk > 0.0 ? 1.0 - exp(-spf / (atk * 4.0)) : 1.0;
  double r_slow = rel > 0.0 ? 1.0 - exp(-spf / (rel * 4.0)) : 1.0;

  state->env_a += (gr - state->env_a) * ((gr > state->env_a) ? a_fast : r_fast);
  state->env_b += (gr - state->env_b) * ((gr > state->env_b) ? a_slow : r_slow);
  if (!isfinite(state->env_a)) {
    state->env_a = 0.0;
  }
  if (!isfinite(state->env_b)) {
    state->env_b = 0.0;
  }

  double gr_env = state->env_a > state->env_b ? state->env_a : state->env_b;

  /* --- apply gain reduction + makeup --- */
  double gain = pow(10.0, (gr_env + makeup) * 0.05);
  if (!isfinite(gain)) {
    gain = 1.0;
  }
  return x * gain;
}

/* Look-ahead limiter modeled on SuperCollider's three-buffer limiter. */
__attribute__((always_inline)) double
ylc_audio_limiter_kernel(LimiterState *state, double spf, int32_t max_samples,
                         double level, double input) {
  if (!state || spf <= 0.0 || max_samples <= 0 || !isfinite(input) ||
      !isfinite(level) || level < 0.0) {
    return input;
  }

  if (state->size != max_samples) {
    state->size = max_samples;
    state->pos = 0;
    state->flips = 0;
    state->slope = 0.0;
    state->level = 1.0;
    state->current_max = 0.0;
    state->previous_max = 0.0;
    for (int32_t i = 0; i < max_samples * 3; i++) {
      state->storage[i] = 0.0;
    }
  }

  int32_t pos = state->pos;
  int32_t input_segment = (2 * state->flips) % 3;
  int32_t output_segment = (2 * state->flips + 2) % 3;
  double *input_buffer = state->storage + input_segment * max_samples;
  double *output_buffer = state->storage + output_segment * max_samples;
  double value = fabs(input);
  input_buffer[pos] = input;

  double output = state->flips >= 2 ? state->level * output_buffer[pos] : 0.0;
  state->level += state->slope;
  if (value > state->current_max) {
    state->current_max = value;
  }

  pos++;
  if (pos >= max_samples) {
    pos = 0;
    double max_value = state->previous_max > state->current_max
                           ? state->previous_max
                           : state->current_max;
    state->previous_max = state->current_max;
    state->current_max = 0.0;

    double next_level = max_value > level ? level / max_value : 1.0;
    state->slope = (next_level - state->level) / (double)max_samples;
    state->flips++;
  }

  state->pos = pos;
  return output;
}

/* pan: distribute a mono signal across N output channels with equal-power
   panning.

   out   - output buffer of N doubles (one per output channel, written here)
   n     - output channel count (compile-time constant at the call site)
   pos   - pan position in [0,1]: 0 = hard first channel, 1 = hard last channel
   signal - the mono (1-lane) input sample

   The position maps to a continuous channel index p = pos*(n-1). The two
   channels bracketing p receive equal-power gains derived from an angle
   theta = p * (pi/2): the lower channel gets cos(theta_local), the upper gets
   sin(theta_local), where theta_local is the fractional part of p scaled to
   [0, pi/2]. All other channels are silent. This generalises stereo
   equal-power panning to any N. */
__attribute__((always_inline)) void
ylc_audio_pan_kernel(double *out, int n, double pos, double signal) {
  if (!out || n <= 0) {
    return;
  }
  if (n == 1) {
    out[0] = signal;
    return;
  }

  double p = pos * (double)(n - 1);
  if (p < 0.0) {
    p = 0.0;
  } else if (p > (double)(n - 1)) {
    p = (double)(n - 1);
  }

  int lo = (int)p;
  if (lo < 0) {
    lo = 0;
  }
  if (lo > n - 2) {
    lo = n - 2;
  }
  double frac = p - (double)lo;

  /* equal-power crossfade between the two bracketing channels */
  double theta = frac * (M_PI / 2.0);
  double gain_lo = cos(theta);
  double gain_hi = sin(theta);

  for (int c = 0; c < n; c++) {
    out[c] = 0.0;
  }
  out[lo] = signal * gain_lo;
  out[lo + 1] = signal * gain_hi;
}
