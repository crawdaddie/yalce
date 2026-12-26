#include "../audio_affinity.c"
#include <assert.h>
#include <stdio.h>
#include <string.h>

#ifdef __linux__

static cpu_set_t original;

static cpu_set_t current_mask(void) {
  cpu_set_t set;
  CPU_ZERO(&set);
  assert(sched_getaffinity(0, sizeof(set), &set) == 0);
  return set;
}

static void set_mask(const cpu_set_t *set) {
  assert(sched_setaffinity(0, sizeof(*set), set) == 0);
}

static bool same_mask(const cpu_set_t *left, const cpu_set_t *right) {
  return memcmp(left, right, sizeof(*left)) == 0;
}

/* The env value only references CPUs the test process is allowed to use. */
static int allowed_cpu(int index) {
  for (int cpu = 0, seen = 0; cpu < CPU_SETSIZE; cpu++) {
    if (CPU_ISSET(cpu, &original) && seen++ == index) {
      return cpu;
    }
  }
  return -1;
}

/* init with `value` set must leave the process mask equal to `expected`. */
static void check_mask(const char *value, const cpu_set_t *expected) {
  setenv("YLC_AUDIO_CPUS", value, 1);
  audio_affinity_init();
  cpu_set_t after = current_mask();
  assert(same_mask(&after, expected));
}

/* Malformed values must leave the mask untouched. */
static void check_rejected(const char *value) {
  cpu_set_t before = current_mask();
  setenv("YLC_AUDIO_CPUS", value, 1);
  audio_affinity_init();
  cpu_set_t after = current_mask();
  assert(same_mask(&after, &before));
}

#endif

int main(void) {
#ifdef __linux__
  original = current_mask();

  int first = allowed_cpu(0);
  int second = allowed_cpu(1);
  int third = allowed_cpu(2);
  assert(first >= 0);

  // Single id.
  cpu_set_t expected;
  CPU_ZERO(&expected);
  CPU_SET(first, &expected);
  char value[64];
  snprintf(value, sizeof(value), "%d", first);
  check_mask(value, &expected);

  // Comma list; skip when the machine allows too few CPUs.
  if (second >= 0) {
    CPU_ZERO(&expected);
    CPU_SET(first, &expected);
    CPU_SET(second, &expected);
    snprintf(value, sizeof(value), "%d,%d", second, first);
    check_mask(value, &expected);
  }

  // Range form, including the single-cpu range edge case.
  if (second >= 0) {
    CPU_ZERO(&expected);
    for (int cpu = second; cpu <= (third >= 0 ? third : second); cpu++) {
      CPU_SET(cpu, &expected);
    }
    snprintf(value, sizeof(value), "%d-%d", second,
             third >= 0 ? third : second);
    check_mask(value, &expected);
  }

  // Malformed values leave the mask untouched.
  check_rejected("");
  check_rejected("abc");
  check_rejected("5-");
  check_rejected("1,,2");
  check_rejected("-3");
  check_rejected("3-1");
  check_rejected("1-2-3");
  check_rejected("1,");
  char overflow[32];
  snprintf(overflow, sizeof(overflow), "%d", CPU_SETSIZE);
  check_rejected(overflow);

  // Unset env: the default mask applies (fast CPUs only); without a
  // readable cpufreq topology the mask stays as-is.
  unsetenv("YLC_AUDIO_CPUS");
  cpu_set_t expected_default;
  audio_affinity_init();
  cpu_set_t after_default = current_mask();
  if (default_mask(&expected_default)) {
    assert(same_mask(&after_default, &expected_default));
  } else {
    assert(same_mask(&after_default, &original));
  }

  // Explicit opt-out keeps whatever mask is active.
  cpu_set_t before = current_mask();
  setenv("YLC_AUDIO_CPUS", "all", 1);
  audio_affinity_init();
  cpu_set_t after = current_mask();
  assert(same_mask(&after, &before));

  set_mask(&original);
  puts("audio affinity mask: passed");
#endif
  return 0;
}
