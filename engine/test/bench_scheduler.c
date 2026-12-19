#include "../engine_core.h"
#include "../scheduling.h"
#include <assert.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

enum { RATE = 48000, TASKS = 128, STEPS = 4096, LOOKUPS = 200000,
       BATCH = 64, BATCHES = 10000, WARMUP = 100 };
static const double NS_PER_SEC = 1e9;
static atomic_int done;
static int remaining[TASKS];
static int finished;
static double wall_start, cpu_start, wall_end, cpu_end;

static double now(clockid_t clock) {
  struct timespec value;
  assert(clock_gettime(clock, &value) == 0);
  return value.tv_sec * NS_PER_SEC + value.tv_nsec;
}

static void start(void) {
  wall_start = now(CLOCK_MONOTONIC);
  cpu_start = now(CLOCK_PROCESS_CPUTIME_ID);
}

static void stop(void) {
  cpu_end = now(CLOCK_PROCESS_CPUTIME_ID);
  wall_end = now(CLOCK_MONOTONIC);
}

static void report(const char *workload, unsigned count) {
  printf("{\"workload\":\"%s\",\"operations\":%u,\"wall_ns\":%.0f,"
         "\"cpu_ns\":%.0f,\"ns_per_op\":%.3f}\n",
         workload, count, wall_end - wall_start, cpu_end - cpu_start,
         (cpu_end - cpu_start) / count);
}

// Keep callback code identical while changing only the shared engine.
static void step(void *raw, uint64_t tick) {
  int *left = raw;
  if (--*left > 0) {
    assert(ylc_schedule_current_task_event(tick, 0.) != NULL);
    return;
  }
  ylc_complete_current_task();
  if (++finished == TASKS) {
    stop();
    atomic_store(&done, 1);
  }
}

static void unused(void *raw, uint64_t tick) {
  (void)raw;
  (void)tick;
  abort();
}

void scheduler_wake(void);

static void scheduler(void) {
  for (int i = 0; i < TASKS; i++) {
    remaining[i] = STEPS;
    assert(ylc_play_pattern_start(0., step, &remaining[i]) != NULL);
  }
  start();
  assert(scheduler_event_loop() == 0);
  scheduler_wake();
  struct timespec pause = {.tv_nsec = 1000000};
  while (!atomic_load(&done)) {
    nanosleep(&pause, NULL);
  }
  for (int i = 0; i < TASKS; i++) {
    assert(remaining[i] == 0);
  }
  report("scheduler128", TASKS * STEPS);
}

// Measure the current registry scan using its last valid handle.
static void lookup(int tasks) {
  void *last = NULL;
  for (int i = 0; i < tasks; i++) {
    last = ylc_play_pattern_start(0., unused, &done);
    assert(last);
  }
  for (int i = 0; i < WARMUP; i++) {
    assert(!task_is_muted(last));
  }
  start();
  for (int i = 0; i < LOOKUPS; i++) {
    assert(!task_is_muted(last));
  }
  stop();
  report(tasks == 256 ? "lookup256" : "lookup4096", LOOKUPS);
}

// Exercise enqueue, sample ordering, scalar writes and post-processing.
static void events(void) {
  double samples[BUF_SIZE] = {0};
  Node inlet = {.output = {.layout = 1, .size = BUF_SIZE, .buf = samples}};
  Node node = {.num_inputs = 1};
  node.connections[0].source_node_index = (uint64_t)&inlet;
  audio_instruction msg = {.type = NODE_SET_SCALAR,
      .payload.NODE_SET_SCALAR = {.target = &node, .input = 0, .value = .5}};
  for (int block = -WARMUP; block < BATCHES; block++) {
    if (block == 0) {
      start();
    }
    for (int i = 0; i < BATCH; i++) {
      msg.tick = (uint64_t)((i * 37) % BUF_SIZE);
      push_msg(&ctx.msg_queue, msg);
    }
    process_audio_events_pre(0, BUF_SIZE, &ctx.msg_queue);
    process_audio_events_post();
  }
  stop();
  assert(atomic_load(&ctx.msg_queue.num_msgs) == 0);
  for (int i = 0; i < BUF_SIZE; i++) {
    assert(samples[i] == .5);
  }
  report("events64", BATCH * BATCHES);
}

int main(int argc, char **argv) {
  assert(argc == 2);
  ctx.sample_rate = RATE;
  ctx.spf = 1. / RATE;
  if (strcmp(argv[1], "scheduler128") == 0) {
    scheduler();
  } else if (strcmp(argv[1], "events64") == 0) {
    events();
  } else {
    assert(strcmp(argv[1], "lookup256") == 0 ||
           strcmp(argv[1], "lookup4096") == 0);
    lookup(strcmp(argv[1], "lookup256") == 0 ? 256 : 4096);
  }
  return 0;
}
