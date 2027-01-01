#define _GNU_SOURCE
#include "audio_affinity.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef __linux__
#include <sched.h>
#include <stdbool.h>
#include <unistd.h>

/* Restrict the whole process to a CPU list like "0", "0,2,5", "0-13".
   Threads keep freedom to migrate inside the mask, so bursts of external
   load stall audio far less than per-thread pinning would. Applied to the
   initializing thread; every engine thread created afterwards inherits it. */
static void apply_process_mask(const char *entry) {
  cpu_set_t set;
  CPU_ZERO(&set);
  const char *cursor = entry;
  bool any = false;
  bool expect_term = false;

  for (;;) {
    char *end;
    long first = strtol(cursor, &end, 10);
    if (end == cursor || first < 0 || first >= CPU_SETSIZE) {
      break;
    }

    long last = first;
    cursor = end;
    if (*cursor == '-') {
      last = strtol(cursor + 1, &end, 10);
      if (end == cursor + 1 || last < first || last >= CPU_SETSIZE) {
        break;
      }
      cursor = end;
    }

    for (long cpu = first; cpu <= last; cpu++) {
      CPU_SET((int)cpu, &set);
    }
    any = true;
    expect_term = false;

    if (*cursor == ',') {
      cursor++;
      expect_term = true;
      continue;
    }
    break;
  }

  if (!any || expect_term || *cursor != '\0') {
    fprintf(stderr, "YLC_AUDIO_CPUS must be CPU ids, ranges or lists\n");
    return;
  }
  if (sched_setaffinity(0, sizeof(set), &set) != 0) {
    perror("YLC_AUDIO_CPUS: cannot set the process CPU mask");
  }
}

/* Default mask: keep only CPUs whose top frequency is within
   FAST_CPU_MIN_PERMILLE of the fastest allowed one, so worker threads never
   land on low-power cores (e.g. a laptop's 2.5 GHz E-cores next to 5.1 GHz
   P-cores). Returns false — leaving the mask untouched — when any allowed
   CPU lacks a cpufreq entry or too few CPUs would remain. */
enum { FAST_CPU_MIN_PERMILLE = 800, DEFAULT_MASK_MIN_CPUS = 2 };

static bool cpu_top_freq(int cpu, long *khz) {
  char path[80];
  snprintf(path, sizeof(path),
           "/sys/devices/system/cpu/cpu%d/cpufreq/cpuinfo_max_freq", cpu);
  FILE *file = fopen(path, "r");
  if (!file) {
    return false;
  }
  bool ok = fscanf(file, "%ld", khz) == 1;
  fclose(file);
  return ok;
}

static bool default_mask(cpu_set_t *set) {
  cpu_set_t allowed;
  if (sched_getaffinity(0, sizeof(allowed), &allowed) != 0) {
    return false;
  }

  long top[CPU_SETSIZE];
  long fastest = 0;
  int allowed_count = 0;
  for (int cpu = 0; cpu < CPU_SETSIZE; cpu++) {
    if (!CPU_ISSET(cpu, &allowed)) {
      continue;
    }
    if (!cpu_top_freq(cpu, &top[cpu])) {
      return false;
    }
    if (top[cpu] > fastest) {
      fastest = top[cpu];
    }
    allowed_count++;
  }

  CPU_ZERO(set);
  int kept = 0;
  for (int cpu = 0; cpu < CPU_SETSIZE; cpu++) {
    if (CPU_ISSET(cpu, &allowed) &&
        top[cpu] * 1000 >= fastest * FAST_CPU_MIN_PERMILLE) {
      CPU_SET(cpu, set);
      kept++;
    }
  }
  return allowed_count > 0 && kept >= DEFAULT_MASK_MIN_CPUS;
}

int audio_affinity_cpu_count(void) {
  cpu_set_t allowed;
  if (sched_getaffinity(0, sizeof(allowed), &allowed) != 0) {
    return -1;
  }
  return CPU_COUNT(&allowed);
}

void audio_affinity_init(void) {
  const char *mask = getenv("YLC_AUDIO_CPUS");
  if (mask) {
    if (strcmp(mask, "all") != 0) {
      apply_process_mask(mask);
    }
    return;
  }

  cpu_set_t set;
  if (!default_mask(&set)) {
    return;
  }
  if (sched_setaffinity(0, sizeof(set), &set) != 0) {
    perror("audio affinity: cannot set the default CPU mask");
  }
}

#else
void audio_affinity_init(void) {
  if (getenv("YLC_AUDIO_CPUS")) {
    fputs("YLC_AUDIO_CPUS is only supported on Linux\n", stderr);
  }
}

int audio_affinity_cpu_count(void) { return -1; }
#endif
