#include "audio_profile.h"
#include "audio_clock.h"
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { SAMPLE_LIMIT = 65536, PERCENTILE_SCALE = 1000 };
static const double US_PER_SECOND = 1000000.;

static atomic_bool enabled;
static atomic_uint published;
static atomic_uint dropped;
static atomic_uint underflow_notices;
static atomic_uint underflow_writes;
// shortcut: keep the first 65536 callbacks, stream samples for longer captures.
static AudioProfileSample samples[SAMPLE_LIMIT];
static _Thread_local AudioProfileSample *active;

void audio_profile_init(void) {
  const char *setting = getenv("YLC_AUDIO_PROFILE");
  if (setting && strcmp(setting, "1") == 0 && atexit(audio_profile_report) == 0) {
    atomic_store(&enabled, true);
  }
}

double audio_profile_now(void) { return active ? audio_clock_now() : 0.; }

void audio_profile_begin(AudioProfileSample *sample) {
  if (atomic_load(&enabled)) {
    *sample = (AudioProfileSample){.started = audio_clock_now()};
    active = sample;
  }
}

void audio_profile_add(AudioProfileMetric metric, double start) {
  if (!active) {
    return;
  }

  double elapsed = audio_clock_now() - start;
  if (elapsed >= 0.) {
    active->elapsed[metric] += elapsed;
  }
  active->rebuilds += metric == PROFILE_REBUILD;
  active->batches += metric == PROFILE_WORKER_WAIT;
}

void audio_profile_end(int frames, double seconds_per_frame) {
  AudioProfileSample *sample = active;
  active = NULL;
  if (!sample || frames <= 0) {
    return;
  }

  sample->elapsed[PROFILE_CALLBACK] = audio_clock_now() - sample->started;
  sample->budget = frames * seconds_per_frame;
  if (!(sample->elapsed[PROFILE_CALLBACK] >= 0. && sample->budget > 0.)) {
    return;
  }
  unsigned index = atomic_load_explicit(&published, memory_order_relaxed);
  if (index >= SAMPLE_LIMIT) {
    atomic_fetch_add_explicit(&dropped, 1, memory_order_relaxed);
    return;
  }

  // The output callback is the sole writer and publishes immutable samples.
  samples[index] = *sample;
  atomic_store_explicit(&published, index + 1, memory_order_release);
}

bool audio_profile_underrun(AudioUnderrun source) {
  if (!atomic_load(&enabled)) {
    return false;
  }

  atomic_uint *counter = source == PROFILE_UNDERFLOW_NOTICE
                             ? &underflow_notices : &underflow_writes;
  atomic_fetch_add_explicit(counter, 1, memory_order_relaxed);
  return true;
}

static int compare_times(const void *a, const void *b) {
  double left = *(const double *)a;
  double right = *(const double *)b;
  return (left > right) - (left < right);
}

static double percentile(const double *sorted, unsigned count, unsigned rank) {
  unsigned index = (count * rank + PERCENTILE_SCALE - 1) / PERCENTILE_SCALE;
  return sorted[index - 1];
}

static void report_times(const char *label, double *values, unsigned count) {
  qsort(values, count, sizeof(*values), compare_times);
  fprintf(stderr, "[audio profile] %s p50=%.3f p99=%.3f p99.9=%.3f max=%.3f\n",
          label, percentile(values, count, 500), percentile(values, count, 990),
          percentile(values, count, 999), values[count - 1]);
}

void audio_profile_report(void) {
  if (!atomic_exchange(&enabled, false)) {
    return;
  }

  unsigned count = atomic_load_explicit(&published, memory_order_acquire);
  unsigned over_budget = 0;
  unsigned rebuilds = 0;
  unsigned batches = 0;
  double audio_seconds = 0.;
  for (unsigned i = 0; i < count; i++) {
    over_budget += samples[i].elapsed[PROFILE_CALLBACK] > samples[i].budget;
    rebuilds += samples[i].rebuilds;
    batches += samples[i].batches;
    audio_seconds += samples[i].budget;
  }
  fprintf(stderr,
          "[audio profile] callbacks=%u audio_seconds=%.3f dropped=%u "
          "over_budget=%u rebuilds=%u batches=%u underrun_notices=%u underrun_writes=%u\n",
          count, audio_seconds, atomic_load(&dropped), over_budget, rebuilds, batches,
          atomic_load(&underflow_notices), atomic_load(&underflow_writes));
  if (count == 0) {
    return;
  }

  double *values = malloc(count * sizeof(*values));
  if (!values) {
    fputs("[audio profile] percentile allocation failed\n", stderr);
    return;
  }

  for (unsigned i = 0; i < count; i++) {
    values[i] = 100. * samples[i].elapsed[PROFILE_CALLBACK] / samples[i].budget;
  }
  report_times("budget_pct", values, count);

  const char *const labels[] = {"callback_us", "render_us", "rebuild_us", "worker_wait_us",
                                "ready_wait_us"};
  for (int metric = 0; metric < PROFILE_METRIC_COUNT; metric++) {
    for (unsigned i = 0; i < count; i++) {
      values[i] = samples[i].elapsed[metric] * US_PER_SECOND;
    }
    report_times(labels[metric], values, count);
  }
  free(values);
}
