#include "render_workers.h"
#include "audio_affinity.h"
#include "audio_profile.h"
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

enum { DEFAULT_WORKERS = 8, MAX_WORKERS = 32 };

static pthread_t threads[MAX_WORKERS];
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t ready = PTHREAD_COND_INITIALIZER;
static pthread_cond_t done = PTHREAD_COND_INITIALIZER;
static atomic_int thread_count;
static bool stopping;
static unsigned generation;
static int pending;
static int participants;
static int job_count;
static void (*job_perform)(void *, int);
static void *job_data;

static void run_chunk(int lane) {
  int begin = (int)((int64_t)job_count * lane / participants);
  int end = (int)((int64_t)job_count * (lane + 1) / participants);
  for (int i = begin; i < end; i++) {
    job_perform(job_data, i);
  }
}

static void *worker(void *arg) {
  int lane = (int)(intptr_t)arg;
  unsigned seen = 0;

  pthread_mutex_lock(&lock);
  for (;;) {
    while (!stopping && seen == generation) {
      pthread_cond_wait(&ready, &lock);
    }
    if (stopping) {
      pthread_mutex_unlock(&lock);
      return NULL;
    }
    seen = generation;
    if (lane >= participants) {
      continue;
    }

    pthread_mutex_unlock(&lock);
    run_chunk(lane);
    pthread_mutex_lock(&lock);
    if (--pending == 0) {
      pthread_cond_broadcast(&done);
    }
  }
}

static void stop_workers(void) {
  pthread_mutex_lock(&lock);
  int count = atomic_exchange(&thread_count, 0);
  while (participants) {
    pthread_cond_wait(&done, &lock);
  }
  stopping = true;
  pthread_cond_broadcast(&ready);
  pthread_mutex_unlock(&lock);

  for (int i = 0; i < count; i++) {
    pthread_join(threads[i], NULL);
  }
}

static void start_workers(void) {
  const char *setting = getenv("YLC_AUDIO_WORKERS");
  long requested = DEFAULT_WORKERS;
  if (setting) {
    char *end;
    requested = strtol(setting, &end, 10);
    if (end == setting || *end || requested < 0 || requested > MAX_WORKERS) {
      fprintf(stderr, "YLC_AUDIO_WORKERS must be between 0 and %d\n",
              MAX_WORKERS);
      return;
    }
  }
  audio_affinity_init((int)requested);
  if (requested == 0 || atexit(stop_workers) != 0) {
    return;
  }

  int count = 0;
  while (count < requested &&
         pthread_create(&threads[count], NULL, worker,
                        (void *)(intptr_t)(count + 1)) == 0) {
    audio_affinity_pin_worker(threads[count], count);
    count++;
  }
  atomic_store(&thread_count, count);
  if (count != requested) {
    fprintf(stderr, "Audio workers started: %d of %ld\n", count, requested);
  }
}

void render_workers_init(void) {
  static pthread_once_t once = PTHREAD_ONCE_INIT;
  pthread_once(&once, start_workers);
}

bool render_workers_active(void) { return atomic_load(&thread_count) > 0; }

bool render_workers_run(int jobs, void (*perform)(void *, int), void *data) {
  pthread_mutex_lock(&lock);
  int workers = atomic_load(&thread_count);
  if (workers == 0 || jobs < 2 || participants) {
    pthread_mutex_unlock(&lock);
    return false;
  }

  // The audio thread takes lane zero and joins the workers before mixing.
  participants = workers < jobs ? workers + 1 : jobs;
  pending = participants - 1;
  job_count = jobs;
  job_perform = perform;
  job_data = data;
  generation++;
  pthread_cond_broadcast(&ready);
  pthread_mutex_unlock(&lock);

  run_chunk(0);

  // shortcut: blocking barrier for the prototype, measure before live use.
  double wait_start = audio_profile_now();
  pthread_mutex_lock(&lock);
  while (pending) {
    pthread_cond_wait(&done, &lock);
  }
  participants = 0;
  pthread_cond_broadcast(&done);
  pthread_mutex_unlock(&lock);
  audio_profile_add(PROFILE_WORKER_WAIT, wait_start);
  return true;
}
