#include "audio_profile.h"
#ifndef YLC_AUDIO_PROFILE_BUILD
// Keep the YLC binding available in normal builds.
void audio_profile_report(void) {}
#else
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

// Single dispatcher publishes the start with the jobs and collects after the barrier.
static struct {
  _Alignas(64) AudioProfileSample sample;
} helpers[AUDIO_MAX_WORKERS];
static _Thread_local bool helper;
static double dispatched;

void audio_profile_worker(int index) {
  helper = true;
  active = &helpers[index].sample;
}

void audio_profile_dispatch(void) {
  dispatched = audio_profile_now();
  if (dispatched) {
    active->last_dsp = 0.;
  }
}

void audio_profile_reject(void) {
  if (active) {
    active->rejected_plans++;
  }
}

void audio_profile_skip(void) {
  if (active) {
    active->skipped++;
  }
}

void audio_profile_collect(int workers, double resumed) {
  if (!dispatched) {
    return;
  }
  double duration = resumed - dispatched;
  if (duration > 0.) {
    active->helper_capacity += workers * duration;
  }
  double first = 0.;
  double last = active->last_dsp;
  for (int i = 0; i < workers; i++) {
    AudioProfileSample *s = &helpers[i].sample;
    active->helper_jobs[i] += s->jobs;
    active->elapsed[PROFILE_HELPER_DSP] += s->elapsed[PROFILE_DSP];
    active->elapsed[PROFILE_HELPER_READY] += s->elapsed[PROFILE_READY_WAIT];
    active->elapsed[PROFILE_HELPER_LOCK] += s->elapsed[PROFILE_GRAPH_LOCK];
    if (s->jobs && (!first || s->started < first)) {
      first = s->started;
    }
    if (s->jobs && s->last_dsp > last) {
      last = s->last_dsp;
    }
    s->jobs = 0;
    s->elapsed[PROFILE_DSP] = 0.;
    s->elapsed[PROFILE_READY_WAIT] = 0.;
    s->elapsed[PROFILE_GRAPH_LOCK] = 0.;
  }
  if (first > dispatched && first - dispatched > active->elapsed[PROFILE_FIRST_JOB]) {
    active->elapsed[PROFILE_FIRST_JOB] = first - dispatched;
  }
  // Keep the worst dispatch per callback, including callback-last finishes.
  if (last && resumed - last > active->elapsed[PROFILE_COMPLETION_GAP]) {
    active->elapsed[PROFILE_COMPLETION_GAP] = resumed - last;
  }
  dispatched = 0.;
}

void audio_profile_init(void) {
  const char *setting = getenv("YLC_AUDIO_PROFILE");
  if (setting && strcmp(setting, "1") == 0 && atexit(audio_profile_report) == 0) {
    atomic_store(&enabled, true);
  }
}

double audio_profile_now(void) {
  return active && (!helper || dispatched) ? audio_clock_now() : 0.;
}

void audio_profile_begin(AudioProfileSample *sample) {
  if (atomic_load(&enabled)) {
    *sample = (AudioProfileSample){.started = audio_clock_now()};
    active = sample;
  }
}

void audio_profile_add(AudioProfileMetric metric, double start) {
  if (!active || (helper && !dispatched)) {
    return;
  }

  double end = audio_clock_now();
  double elapsed = end - start;
  if (elapsed >= 0.) {
    active->elapsed[metric] += elapsed;
  }
  if (metric == PROFILE_DSP) {
    if (helper && !active->jobs) {
      active->started = start;
    }
    active->last_dsp = end;
    active->jobs++;
  }
  active->chains += metric == PROFILE_CHAIN;
  active->graphs += metric == PROFILE_GRAPH;
  active->sleeps += metric == PROFILE_SLEEP;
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
  unsigned rebuilds = 0, rejected = 0;
  unsigned batches = 0;
  unsigned graphs = 0, chains = 0, sleeps = 0, skipped = 0;
  unsigned long long jobs[AUDIO_MAX_WORKERS + 1] = {0};
  double audio_seconds = 0., helper_capacity = 0., helper_dsp = 0.;
  for (unsigned i = 0; i < count; i++) {
    over_budget += samples[i].elapsed[PROFILE_CALLBACK] > samples[i].budget;
    rebuilds += samples[i].rebuilds;
    rejected += samples[i].rejected_plans;
    batches += samples[i].batches;
    graphs += samples[i].graphs;
    chains += samples[i].chains;
    sleeps += samples[i].sleeps;
    skipped += samples[i].skipped;
    jobs[0] += samples[i].jobs;
    for (int j = 0; j < AUDIO_MAX_WORKERS; j++) {
      jobs[j + 1] += samples[i].helper_jobs[j];
    }
    audio_seconds += samples[i].budget;
    helper_capacity += samples[i].helper_capacity;
    helper_dsp += samples[i].elapsed[PROFILE_HELPER_DSP];
  }
  fprintf(stderr,
          "[audio profile] callbacks=%u audio_seconds=%.3f dropped=%u "
          "over_budget=%u rebuilds=%u rejected_plans=%u batches=%u underrun_notices=%u underrun_writes=%u\n",
          count, audio_seconds, atomic_load(&dropped), over_budget, rebuilds, rejected, batches,
          atomic_load(&underflow_notices), atomic_load(&underflow_writes));
  if (count == 0) {
    return;
  }

  fprintf(stderr, "[audio profile] flat=%u graph=%u chains=%u skipped=%u "
                  "sleeps=%u helper_dsp_pct=%.2f callback_jobs=%llu",
          batches - graphs - chains, graphs, chains, skipped, sleeps,
          helper_capacity > 0. ? 100. * helper_dsp / helper_capacity : 0., jobs[0]);
  for (int i = 1; i <= AUDIO_MAX_WORKERS; i++) {
    if (jobs[i]) {
      fprintf(stderr, " helper%d_jobs=%llu", i, jobs[i]);
    }
  }
  fputc('\n', stderr);

  double *values = malloc(count * sizeof(*values));
  if (!values) {
    fputs("[audio profile] percentile allocation failed\n", stderr);
    return;
  }

  for (unsigned i = 0; i < count; i++) {
    values[i] = 100. * samples[i].elapsed[PROFILE_CALLBACK] / samples[i].budget;
  }
  report_times("budget_pct", values, count);

  const char *const labels[] = {
      "callback_us", "render_us", "rebuild_us", "worker_wait_us",
      "ready_wait_us", "callback_dsp_us", "mix_us", "helper_dsp_us",
      "helper_ready_us", "graph_us", "chain_us", "graph_lock_us",
      "helper_lock_us", "first_helper_us", "spin_us", "sleep_us",
      "completion_gap_us"};
  _Static_assert(sizeof(labels) / sizeof(*labels) == PROFILE_METRIC_COUNT,
                 "missing profile metric label");
  for (int metric = 0; metric < PROFILE_METRIC_COUNT; metric++) {
    for (unsigned i = 0; i < count; i++) {
      values[i] = samples[i].elapsed[metric] * US_PER_SECOND;
    }
    report_times(labels[metric], values, count);
  }
  free(values);
}
#endif
