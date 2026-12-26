#define _GNU_SOURCE
#include "audio_affinity.h"
#include <stdio.h>
#include <stdlib.h>

#ifdef __linux__
#include <sched.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static bool enabled;
static int cpus[CPU_SETSIZE];
static pid_t control_tid;
static _Atomic pid_t callback_tid;

static bool parse_cpu_map(const char *entry, int count, const cpu_set_t *allowed) {
  cpu_set_t used;
  CPU_ZERO(&used);
  for (int i = 0; i < count; i++) {
    char *end;
    long cpu = strtol(entry, &end, 10);
    if (end == entry || cpu < 0 || cpu >= CPU_SETSIZE ||
        !CPU_ISSET(cpu, allowed) || CPU_ISSET(cpu, &used) ||
        *end != (i + 1 == count ? '\0' : ',')) {
      return false;
    }
    CPU_SET(cpu, &used);
    cpus[i] = (int)cpu;
    entry = end + 1;
  }
  return true;
}

void audio_affinity_init(int workers) {
  const char *map = getenv("YLC_AUDIO_CPU_MAP");
  if (!map) {
    return;
  }

  cpu_set_t allowed;
  if (sched_getaffinity(0, sizeof(allowed), &allowed) != 0) {
    perror("YLC_AUDIO_CPU_MAP: cannot read the allowed CPU mask");
    return;
  }
  if (!parse_cpu_map(map, workers + 1, &allowed)) {
    fprintf(stderr, "YLC_AUDIO_CPU_MAP needs %d distinct allowed CPU IDs\n", workers + 1);
    return;
  }
  control_tid = gettid();
  enabled = true;
}

void audio_affinity_pin_worker(pthread_t thread, int worker) {
  if (!enabled) {
    return;
  }
  int cpu = cpus[worker + 1];
  cpu_set_t mask;
  CPU_ZERO(&mask);
  CPU_SET(cpu, &mask);
  int err = pthread_setaffinity_np(thread, sizeof(mask), &mask);
  if (err) {
    fprintf(stderr, "Audio worker %d CPU %d: %s\n", worker, cpu, strerror(err));
  }
}

void audio_affinity_capture(void) {
  // shortcut: capture one backend thread, refresh the ID if streams can restart.
  if (enabled && !atomic_load_explicit(&callback_tid, memory_order_relaxed)) {
    pid_t tid = gettid();
    // The backend may prime the output synchronously on the control thread.
    if (tid != control_tid) {
      atomic_store_explicit(&callback_tid, tid, memory_order_relaxed);
    }
  }
}

void audio_affinity_pin_callback(void) {
  if (!enabled) {
    return;
  }
  enum { STARTUP_POLLS = 250 };
  const struct timespec poll_delay = {.tv_nsec = 1000000};
  pid_t tid = atomic_load_explicit(&callback_tid, memory_order_relaxed);
  for (int i = 0; !tid && i < STARTUP_POLLS; i++) {
    nanosleep(&poll_delay, NULL);
    tid = atomic_load_explicit(&callback_tid, memory_order_relaxed);
  }
  if (!tid) {
    fputs("Could not identify a separate audio callback thread\n", stderr);
    return;
  }

  cpu_set_t mask;
  CPU_ZERO(&mask);
  CPU_SET(cpus[0], &mask);
  if (sched_setaffinity(tid, sizeof(mask), &mask) != 0) {
    perror("Could not pin the audio callback thread");
  }
}
#else
void audio_affinity_init(int workers) {
  (void)workers;
  if (getenv("YLC_AUDIO_CPU_MAP")) {
    fputs("YLC_AUDIO_CPU_MAP is only supported on Linux\n", stderr);
  }
}
void audio_affinity_pin_worker(pthread_t thread, int worker) {
  (void)thread;
  (void)worker;
}
void audio_affinity_capture(void) {}
void audio_affinity_pin_callback(void) {}
#endif
