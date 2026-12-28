#define _GNU_SOURCE
#include "../render_workers.c"
#include "../audio_affinity.c"
#include <assert.h>
#include <stdio.h>
#include <time.h>
#include <unistd.h>


enum { MAX_JOBS = 1000, DISPATCHES = 4000 };
static const long HOLD_NS = 150000000L;

static _Atomic unsigned long long done[UINT16_MAX];
static unsigned jobs_now;
static atomic_int batch_started;
static atomic_int rejected = -1;

static double now_secs(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return (double)t.tv_sec + 1e-9 * (double)t.tv_nsec;
}

/* Every job must run exactly once per dispatch, with a valid index. */
static void job(void *data, int index) {
  (void)data;
  assert(index >= 0 && (unsigned)index < jobs_now);
  atomic_fetch_add(&done[index], 1);
}

/* Holds the batch open long enough to probe the single-dispatcher guard. */
static void slow_job(void *data, int index) {
  (void)data;
  double start = audio_profile_now();
  assert(start > 0.);
  atomic_store(&batch_started, 1);
  double deadline = now_secs() + 1e-9 * (double)HOLD_NS;
  while (now_secs() < deadline) {
    usleep(100);
  }
  audio_profile_add(PROFILE_DSP, start);
}

static void *rejector(void *arg) {
  (void)arg;
  while (atomic_load(&batch_started) == 0) {
    usleep(100);
  }
  // A second dispatcher must not hijack a batch someone else owns.
  bool accepted = render_workers_run(2, job, NULL);
  atomic_store(&rejected, accepted ? 0 : 1);
  return NULL;
}

static void test_steal(void) {
  AudioRenderOp ops[3] = {0};
  AudioRenderPlan plan = {.ops = ops};
  ReadyGraph graph = {.plan = &plan, .lanes = 3};
  push_ready(&graph, 0, 0);
  push_ready(&graph, 0, 1);
  push_ready(&graph, 2, 2);
  assert(take_ready(&graph, 2) == 2);
  assert(take_ready(&graph, 2) == 1);
  assert(take_ready(&graph, 1) == 0);
  assert(take_ready(&graph, 0) == -1);
}

int main(void) {
  test_steal();
  // Before init the pool is inactive and dispatch falls back to serial.
  assert(!render_workers_active());
  assert(!render_workers_run(MAX_JOBS, job, NULL));

  assert(setenv("YLC_AUDIO_WORKERS", "2", 1) == 0);
  render_workers_init();
  assert(render_workers_active());
  assert(!render_workers_run(0, job, NULL));
  assert(!render_workers_run(1, job, NULL));

#ifdef __linux__
  assert(!render_workers_run(CLAIM_MAX_JOBS + 1, job, NULL));
  // Cross both the old packing boundary and the full generation wrap.
  const unsigned boundaries[] = {UINT16_MAX, UINT_MAX};
  jobs_now = 2;
  alarm(5);
  for (unsigned i = 0; i < sizeof(boundaries) / sizeof(*boundaries); i++) {
    atomic_store(&generation, boundaries[i] - 1);
    for (int step = 0; step < 3; step++) {
      assert(render_workers_run(jobs_now, job, NULL));
      assert(atomic_exchange(&done[0], 0) == 1);
      assert(atomic_exchange(&done[1], 0) == 1);
    }
  }
  // The final increment must fit without carrying into the job count.
  jobs_now = CLAIM_MAX_JOBS;
  assert(render_workers_run(jobs_now, job, NULL));
  for (unsigned i = 0; i < jobs_now; i++) {
    assert(atomic_exchange(&done[i], 0) == 1);
  }
  alarm(0);
#endif

  for (int d = 0; d < DISPATCHES; d++) {
    jobs_now = 2 + (unsigned)(d * 37) % (MAX_JOBS - 2);
    assert(render_workers_run((int)jobs_now, job, NULL));

    for (unsigned i = 0; i < jobs_now; i++) {
      assert(atomic_exchange(&done[i], 0) == 1);
    }
  }

  pthread_t thread;
  assert(pthread_create(&thread, NULL, rejector, NULL) == 0);
  AudioProfileSample sample;
  assert(setenv("YLC_AUDIO_PROFILE", "1", 1) == 0);
  audio_profile_init();
  audio_profile_begin(&sample);
  assert(render_workers_run(2, slow_job, NULL));
  audio_profile_end(256, 1. / 48000);
  assert(sample.jobs == 1 && sample.helper_jobs[0] + sample.helper_jobs[1] == 1);
  assert(sample.elapsed[PROFILE_HELPER_DSP] > 0.);
  assert(sample.helper_capacity >= sample.elapsed[PROFILE_HELPER_DSP]);
  assert(sample.elapsed[PROFILE_FIRST_JOB] > 0.);
  assert(sample.elapsed[PROFILE_COMPLETION_GAP] > 0.);
  assert(pthread_join(thread, NULL) == 0);
  assert(atomic_load(&rejected) == 1);

  puts("render workers: passed");
  return 0;
}
