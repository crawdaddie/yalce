/*
 * Tests for scheduling (EventHeap) and audio instructions
 * (audio_instructions_queue, process_msg_queue_pre/post).
 *
 * Build: make -C engine test
 *
 * We #include the .c files directly to access static functions.
 * External dependencies are stubbed below.
 */

#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdatomic.h>

/* ── Headers (types only) ─────────────────────────────────── */

#include "../audio_instructions.h"
#include "../common.h"
#include "../ctx.h"
#include "../node.h"

/* ── Globals required by headers ──────────────────────────── */

Ctx ctx;

/* ── Stubs for functions we don't need ────────────────────── */

void audio_ctx_add(Node *node) { (void)node; }
void audio_ctx_add_before(Node *target, Node *node) {
  (void)target;
  (void)node;
}
void audio_ctx_mark_dirty(void) {}

void node_connect_input(int idx, NodeRef node, NodeRef input) {
  if (!node || idx < 0 || idx >= MAX_INPUTS) {
    return;
  }
  node->connections[idx].input_index = idx;
  node->connections[idx].source_node_index = (uint64_t)input;
  if (idx >= node->num_inputs) {
    node->num_inputs = idx + 1;
  }
}

double pow2table_read(double pos, int tabsize, double *table) {
  (void)pos;
  (void)tabsize;
  (void)table;
  return 0.0;
}

int ctx_sample_rate(void) { return 48000; }
double ctx_spf(void) { return 1.0 / 48000.0; }

/* ── Include source files under test ──────────────────────── */

/* scheduling.c — EventHeap, push_event, pop_event, collect_due_events,
   fire_events, schedule_event, defer_quant */
#include "../scheduling.c"

/* audio_instructions.c — process_msg_queue_pre/post, deferred buffer */
#include "../audio_instructions.c"

/* ── Test helpers ─────────────────────────────────────────── */

static int tests_run = 0;
static int tests_passed = 0;

#define RUN_TEST(fn)                                                           \
  do {                                                                         \
    tests_run++;                                                               \
    printf("  %-50s ", #fn);                                                   \
    fflush(stdout);                                                            \
    fn();                                                                      \
    tests_passed++;                                                            \
    printf("OK\n");                                                            \
  } while (0)

static void reset_heap(void) {
  scheduler_queue.size = 0;
  /* keep existing allocation */
}

static void reset_msg_queue(audio_instructions_queue *q) {
  memset(q, 0, sizeof(audio_instructions_queue));
}

static void reset_deferred(void) { num_deferred = 0; }

static void reset_tasks(void) {
  for (size_t i = 0; i < scheduler_tasks_size; ++i) {
    free(scheduler_tasks[i]->children);
    free(scheduler_tasks[i]);
  }
  free(scheduler_tasks);
  scheduler_tasks = NULL;
  scheduler_tasks_size = 0;
  scheduler_tasks_cap = 0;
  current_task = NULL;
}

static void reset_all(void) {
  reset_heap();
  reset_tasks();
  reset_msg_queue(&ctx.msg_queue);
  reset_deferred();
  atomic_store(&global_sample_position, 0);
}

static void test_scheduler_fds_init(void) {
  scheduler_init_fds();
  assert(scheduler_fds_ready);
}

/* Helper: process all due events (single-threaded equivalent of the
   scheduler thread's inner loop). */
static void process_scheduler_events(uint64_t current_sample) {
  for (;;) {
    pthread_mutex_lock(&scheduler_mutex);
    int count = collect_due_events(current_sample);
    pthread_mutex_unlock(&scheduler_mutex);
    if (count == 0)
      break;
    fire_events(count);
  }
}

/*
 * Create a minimal Node with raw input nodes. This mirrors the new runtime
 * graph model used by process_msg_pre/post.
 * Returns the outer Node*. Caller must free().
 */
typedef struct {
  Node node;
  Node inlet_nodes[MAX_INPUTS];
  double inlet_bufs[MAX_INPUTS][BUF_SIZE];
} MockSynth;

static MockSynth *create_mock_synth(int num_inlets) {
  MockSynth *m = calloc(1, sizeof(MockSynth));

  m->node.num_inputs = num_inlets;

  for (int i = 0; i < num_inlets; i++) {
    m->inlet_nodes[i].output.buf = m->inlet_bufs[i];
    m->inlet_nodes[i].output.layout = 1;
    m->inlet_nodes[i].output.size = BUF_SIZE;
    m->node.connections[i].input_index = i;
    m->node.connections[i].source_node_index = (uint64_t)&m->inlet_nodes[i];
  }

  return m;
}

static void clear_inlet_buf(MockSynth *m, int inlet) {
  memset(m->inlet_bufs[inlet], 0, sizeof(double) * BUF_SIZE);
}

/* ══════════════════════════════════════════════════════════════
   LAYER 1: Pure Data Structure Tests
   ══════════════════════════════════════════════════════════════ */

/* ── EventHeap tests ──────────────────────────────────────── */

static uint64_t recorded_ticks[64];
static int recorded_count;

static void record_tick_cb(void *ud, uint64_t tick) {
  recorded_ticks[recorded_count++] = tick;
}

static void test_heap_insert_pop_order(void) {
  reset_all();
  push_event(record_tick_cb, (void *)1, 300, 0);
  push_event(record_tick_cb, (void *)1, 100, 0);
  push_event(record_tick_cb, (void *)1, 200, 0);

  assert(scheduler_queue.size == 3);

  SchedulerEvent e1 = pop_event(&scheduler_queue);
  SchedulerEvent e2 = pop_event(&scheduler_queue);
  SchedulerEvent e3 = pop_event(&scheduler_queue);

  assert(e1.tick == 100);
  assert(e2.tick == 200);
  assert(e3.tick == 300);
  assert(scheduler_queue.size == 0);
}

static void test_heap_pop_empty(void) {
  reset_all();
  SchedulerEvent e = pop_event(&scheduler_queue);
  assert(e.callback == NULL);
  assert(e.userdata == NULL);
}

static void test_heap_duplicate_ticks(void) {
  reset_all();
  push_event(record_tick_cb, (void *)1, 50, 0);
  push_event(record_tick_cb, (void *)2, 50, 0);
  push_event(record_tick_cb, (void *)3, 50, 0);

  assert(scheduler_queue.size == 3);

  SchedulerEvent e1 = pop_event(&scheduler_queue);
  SchedulerEvent e2 = pop_event(&scheduler_queue);
  SchedulerEvent e3 = pop_event(&scheduler_queue);

  assert(e1.tick == 50);
  assert(e2.tick == 50);
  assert(e3.tick == 50);
  assert(scheduler_queue.size == 0);
}

static void test_heap_equal_dispatch_order(void) {
  reset_all();

  scheduler_queue.events[0] =
      (SchedulerEvent){.tick = 30, .dispatch_tick = 0, .sequence = 0};
  scheduler_queue.size = 1;
  scheduler_queue.events[1] =
      (SchedulerEvent){.tick = 10, .dispatch_tick = 0, .sequence = 1};
  scheduler_queue.size = 2;
  heapify_up(&scheduler_queue, 1);
  scheduler_queue.events[2] =
      (SchedulerEvent){.tick = 20, .dispatch_tick = 0, .sequence = 2};
  scheduler_queue.size = 3;
  heapify_up(&scheduler_queue, 2);

  SchedulerEvent e1 = pop_event(&scheduler_queue);
  SchedulerEvent e2 = pop_event(&scheduler_queue);
  SchedulerEvent e3 = pop_event(&scheduler_queue);

  assert(e1.sequence < e2.sequence);
  assert(e2.sequence < e3.sequence);
  assert(e1.tick == 30);
  assert(e2.tick == 10);
  assert(e3.tick == 20);
}

static void test_heap_single_element(void) {
  reset_all();
  push_event(record_tick_cb, (void *)1, 42, 0);
  assert(scheduler_queue.size == 1);

  SchedulerEvent e = pop_event(&scheduler_queue);
  assert(e.tick == 42);
  assert(scheduler_queue.size == 0);
}

static void test_heap_grow_past_capacity(void) {
  reset_all();
  for (int i = 0; i < 100; i++) {
    push_event(record_tick_cb, (void *)(uintptr_t)i, (uint64_t)(100 - i), 0);
  }
  assert(scheduler_queue.size == 100);
  assert(scheduler_queue.capacity >= 100);

  uint64_t prev_tick = 0;
  for (int i = 0; i < 100; i++) {
    SchedulerEvent e = pop_event(&scheduler_queue);
    assert(e.tick >= prev_tick);
    prev_tick = e.tick;
  }
  assert(scheduler_queue.size == 0);
}

static void test_heap_large_batch(void) {
  reset_all();
  for (int i = 0; i < 1000; i++) {
    uint64_t tick = (uint64_t)((i * 7919) % 10000);
    push_event(record_tick_cb, (void *)1, tick, 0);
  }
  assert(scheduler_queue.size == 1000);

  uint64_t prev = 0;
  for (int i = 0; i < 1000; i++) {
    SchedulerEvent e = pop_event(&scheduler_queue);
    assert(e.tick >= prev);
    prev = e.tick;
  }
  assert(scheduler_queue.size == 0);
}

static void test_heap_interleaved_push_pop(void) {
  reset_all();
  push_event(record_tick_cb, (void *)1, 50, 0);
  push_event(record_tick_cb, (void *)1, 10, 0);

  SchedulerEvent e = pop_event(&scheduler_queue);
  assert(e.tick == 10);

  push_event(record_tick_cb, (void *)1, 30, 0);

  e = pop_event(&scheduler_queue);
  assert(e.tick == 30);

  e = pop_event(&scheduler_queue);
  assert(e.tick == 50);

  assert(scheduler_queue.size == 0);
}

/* ── audio_instructions_queue tests ──────────────────────── */

static void test_queue_push_pop_single(void) {
  reset_all();
  audio_instructions_queue *q = &ctx.msg_queue;

  audio_instruction msg = {.type = NODE_SET_SCALAR, .tick = 100};
  msg.payload.NODE_SET_SCALAR.value = 0.75;

  push_msg(q, msg);
  assert(q->num_msgs == 1);

  audio_instruction out = pop_msg(q);
  assert(out.tick == 100);
  assert(out.type == NODE_SET_SCALAR);
  assert(out.payload.NODE_SET_SCALAR.value == 0.75);
  assert(q->num_msgs == 0);
}

static void test_queue_fill_to_capacity(void) {
  reset_all();
  audio_instructions_queue *q = &ctx.msg_queue;

  for (int i = 0; i < MSG_QUEUE_MAX_SIZE; i++) {
    audio_instruction msg = {.type = NODE_SET_SCALAR, .tick = (uint64_t)i};
    push_msg(q, msg);
  }
  assert(q->num_msgs == MSG_QUEUE_MAX_SIZE);

  for (int i = 0; i < MSG_QUEUE_MAX_SIZE; i++) {
    audio_instruction out = pop_msg(q);
    assert(out.tick == (uint64_t)i);
  }
  assert(q->num_msgs == 0);
}

static void test_queue_wraparound(void) {
  reset_all();
  audio_instructions_queue *q = &ctx.msg_queue;

  /* Push 200, pop 200 */
  for (int i = 0; i < 200; i++) {
    audio_instruction msg = {.type = NODE_SET_SCALAR, .tick = (uint64_t)i};
    push_msg(q, msg);
  }
  for (int i = 0; i < 200; i++) {
    audio_instruction out = pop_msg(q);
    assert(out.tick == (uint64_t)i);
  }
  assert(q->num_msgs == 0);

  /* Now write_ptr and read_ptr are at 200. Push another 200. */
  for (int i = 0; i < 200; i++) {
    audio_instruction msg = {.type = NODE_SET_SCALAR,
                             .tick = (uint64_t)(1000 + i)};
    push_msg(q, msg);
  }
  assert(q->num_msgs == 200);

  for (int i = 0; i < 200; i++) {
    audio_instruction out = pop_msg(q);
    assert(out.tick == (uint64_t)(1000 + i));
  }
  assert(q->num_msgs == 0);
}

static void test_queue_num_msgs_tracking(void) {
  reset_all();
  audio_instructions_queue *q = &ctx.msg_queue;

  assert(q->num_msgs == 0);

  for (int i = 0; i < 10; i++) {
    audio_instruction msg = {.type = NODE_SET_SCALAR, .tick = 0};
    push_msg(q, msg);
    assert(q->num_msgs == i + 1);
  }

  for (int i = 9; i >= 0; i--) {
    pop_msg(q);
    assert(q->num_msgs == i);
  }
}

enum { QUEUE_THREAD_MESSAGES = 100000 };

typedef struct {
  audio_instructions_queue queue;
  atomic_bool producer_done;
  int consumed;
} QueueThreadTest;

static void *queue_producer(void *raw) {
  QueueThreadTest *test = raw;
  for (int i = 0; i < QUEUE_THREAD_MESSAGES; i++) {
    while (test->queue.num_msgs == MSG_QUEUE_MAX_SIZE) {
      sched_yield();
    }
    push_msg(&test->queue,
             (audio_instruction){.type = NODE_ADD, .tick = (uint64_t)i});
  }
  atomic_store(&test->producer_done, true);
  return NULL;
}

static void *queue_consumer(void *raw) {
  QueueThreadTest *test = raw;
  int expected = 0;
  while (!atomic_load(&test->producer_done) || test->queue.num_msgs > 0) {
    if (test->queue.num_msgs == 0) {
      sched_yield();
      continue;
    }
    audio_instruction msg = pop_msg(&test->queue);
    assert(msg.tick == (uint64_t)expected++);
  }
  test->consumed = expected;
  return NULL;
}

static void test_queue_thread_safety(void) {
  QueueThreadTest test = {0};
  pthread_t producer;
  pthread_t consumer;

  assert(pthread_create(&producer, NULL, queue_producer, &test) == 0);
  assert(pthread_create(&consumer, NULL, queue_consumer, &test) == 0);
  assert(pthread_join(producer, NULL) == 0);
  assert(pthread_join(consumer, NULL) == 0);
  assert(test.consumed == QUEUE_THREAD_MESSAGES);
}

/* ══════════════════════════════════════════════════════════════
   LAYER 1.5: Scheduler Logic (single-threaded, no real threads)
   ══════════════════════════════════════════════════════════════ */

static void test_process_events_fires_due(void) {
  reset_all();

  recorded_count = 0;
  push_event(record_tick_cb, (void *)1, 100, 0);
  push_event(record_tick_cb, (void *)1, 200, 0);
  push_event(record_tick_cb, (void *)1, 300, 0);

  /* Process at tick 150: only tick 100 should fire */
  process_scheduler_events(150);

  assert(recorded_count == 1);
  assert(recorded_ticks[0] == 100);

  /* Process at 300: ticks 200 and 300 fire */
  process_scheduler_events(300);

  assert(recorded_count == 3);
  assert(recorded_ticks[1] == 200);
  assert(recorded_ticks[2] == 300);
}

static void test_process_events_none_due(void) {
  reset_all();
  recorded_count = 0;

  push_event(record_tick_cb, (void *)1, 500, 0);

  process_scheduler_events(100);

  assert(recorded_count == 0);
  assert(scheduler_queue.size == 1);
}

/* Test that a callback can re-schedule without corrupting the heap */
static void reschedule_cb(void *ud, uint64_t tick) {
  int *count = (int *)ud;
  (*count)++;
  if (*count < 3) {
    push_event(reschedule_cb, ud, 100, tick);
  }
}

static void test_process_events_reschedule(void) {
  reset_all();
  int count = 0;

  push_event(reschedule_cb, &count, 100, 0);

  process_scheduler_events(100);
  assert(count == 1);

  process_scheduler_events(200);
  assert(count == 2);

  process_scheduler_events(300);
  assert(count == 3);
  assert(scheduler_queue.size == 0);
}

static void test_defer_quant_alignment(void) {
  reset_all();
  ctx.sample_rate = 48000;

  /* At sample 0, quant 1.0s -> target = 48000 */
  atomic_store(&global_sample_position, 0);
  defer_quant(1.0, (DeferQuantCallback)record_tick_cb);
  assert(scheduler_queue.size == 1);
  assert(scheduler_queue.events[0].tick == 48000);

  reset_heap();

  /* At sample 1000, quant 0.5s (24000 samples) -> next boundary = 24000 */
  atomic_store(&global_sample_position, 1000);
  defer_quant(0.5, (DeferQuantCallback)record_tick_cb);
  assert(scheduler_queue.size == 1);
  assert(scheduler_queue.events[0].tick == 24000);

  reset_heap();

  /* At exact boundary: sample 48000, quant 1.0s -> next boundary = 96000 */
  atomic_store(&global_sample_position, 48000);
  defer_quant(1.0, (DeferQuantCallback)record_tick_cb);
  assert(scheduler_queue.size == 1);
  assert(scheduler_queue.events[0].tick == 96000);
}

static void test_schedule_event_conversion(void) {
  reset_all();
  ctx.sample_rate = 48000;

  /* 1 second delay from tick 0 -> tick 48000 */
  int dummy = 42;
  schedule_event(0, 1.0, record_tick_cb, &dummy);
  assert(scheduler_queue.size == 1);
  assert(scheduler_queue.events[0].tick == 48000);

  reset_heap();

  /* NULL userdata -> early return, nothing pushed */
  schedule_event(0, 1.0, record_tick_cb, NULL);
  assert(scheduler_queue.size == 0);
}

static uint64_t fractional_ticks[5];
static int fractional_count;

static void fractional_reschedule_cb(void *userdata, uint64_t tick) {
  (void)userdata;
  fractional_ticks[fractional_count++] = tick;

  if (fractional_count < 5) {
    ylc_schedule_current_task_event(tick, 1.5 / 48000.0);
    return;
  }

  ylc_complete_current_task();
}

static void test_fractional_task_delay(void) {
  reset_all();
  ctx.sample_rate = 48000;
  fractional_count = 0;

  void *handle = ylc_play_pattern_start(
      0.0, fractional_reschedule_cb, &fractional_count);
  assert(handle != NULL);

  process_scheduler_events(100);

  assert(fractional_count == 5);
  assert(fractional_ticks[0] == 0);
  assert(fractional_ticks[1] == 1);
  assert(fractional_ticks[2] == 3);
  assert(fractional_ticks[3] == 4);
  assert(fractional_ticks[4] == 6);
}

static void lookahead_once_cb(void *userdata, uint64_t tick) {
  (void)userdata;
  ylc_schedule_current_task_event(tick, 2000.0 / 48000.0);
}

static void test_task_lookahead_tick(void) {
  reset_all();
  ctx.sample_rate = 48000;
  const uint64_t step_samples = 2000;
  const uint64_t lookahead_samples =
      BUF_SIZE * SCHEDULER_LOOKAHEAD_SUBBLOCKS;
  const uint64_t next_tick =
      step_samples * (lookahead_samples / step_samples + 1);

  void *handle =
      ylc_play_pattern_start(0.0, lookahead_once_cb, &fractional_count);
  assert(handle != NULL);

  process_scheduler_events(0);

  assert(scheduler_queue.size == 1);
  assert(scheduler_queue.events[0].tick == next_tick);
  assert(scheduler_queue.events[0].dispatch_tick ==
         next_tick - lookahead_samples);

  cancel_task(handle);
}

static void zero_tick_cb(void *userdata, uint64_t tick) {
  assert(tick == 0);
  assert(get_tl_tick() == tick);
  atomic_store(&global_sample_position, 256);
  assert(get_tl_tick() == tick);
  ylc_complete_current_task();
}

static void test_zero_tick_stays_fixed(void) {
  reset_all();
  int userdata = 0;
  ylc_play_pattern_start(0., zero_tick_cb, &userdata);
  process_scheduler_events(0);
  assert(get_tl_tick() == 256);
}

static void complete_only_cb(void *userdata, uint64_t tick);
static int future_parent_steps;
static uint64_t future_child_tick;

static void record_child_tick(void *userdata, uint64_t tick) {
  (void)userdata;
  future_child_tick = tick;
  ylc_complete_current_task();
}

static void fork_at_future_tick(void *userdata, uint64_t tick) {
  (void)userdata;
  future_parent_steps++;
  if (future_parent_steps == 1) {
    ylc_schedule_current_task_event(tick, 1.0);
    return;
  }

  ylc_play_pattern_start(0.0, record_child_tick, &future_parent_steps);
  ylc_complete_current_task();
}

static void test_fork_uses_logical_tick(void) {
  reset_all();
  ctx.sample_rate = 48000;
  future_parent_steps = 0;
  future_child_tick = 0;

  void *parent =
      ylc_play_pattern_start(0.0, fork_at_future_tick, &future_parent_steps);
  assert(parent != NULL);

  process_scheduler_events(0);
  assert(scheduler_queue.size == 1);

  atomic_store(&global_sample_position, 39808);
  process_scheduler_events(39808);

  assert(future_child_tick == 48000);

  cancel_task(parent);
}

static int task_step_count = 0;
static void *task_child_handle = NULL;

static void reschedule_once_cb(void *userdata, uint64_t tick) {
  (void)userdata;
  task_step_count++;
  if (task_step_count == 1) {
    ylc_schedule_current_task_event(tick, 1.0);
  } else {
    ylc_complete_current_task();
  }
}

static void complete_only_cb(void *userdata, uint64_t tick) {
  (void)userdata;
  (void)tick;
  task_step_count++;
  ylc_complete_current_task();
}

static void spawn_child_cb(void *userdata, uint64_t tick) {
  (void)userdata;
  (void)tick;
  task_step_count++;
  task_child_handle = ylc_play_pattern_start(1.0, complete_only_cb,
                                             (void *)&task_step_count);
  ylc_complete_current_task();
}

static void spawn_after_cancel_cb(void *userdata, uint64_t tick) {
  (void)userdata;
  (void)tick;
  task_step_count++;

  cancel_task(current_task);
  task_child_handle = ylc_play_pattern_start(1.0, complete_only_cb,
                                             (void *)&task_step_count);
}

static void test_play_pattern_cancel_returned_handle(void) {
  reset_all();
  ctx.sample_rate = 48000;
  task_step_count = 0;

  void *handle =
      ylc_play_pattern_start(0.0, reschedule_once_cb, (void *)&task_step_count);
  assert(handle != NULL);
  assert(scheduler_queue.size == 1);

  process_scheduler_events(0);
  assert(task_step_count == 1);
  assert(scheduler_queue.size == 1);

  cancel_task(handle);
  process_scheduler_events(48000);
  assert(task_step_count == 1);
  assert(scheduler_queue.size == 0);
}

static void test_play_pattern_cancel_parent_cancels_child(void) {
  reset_all();
  ctx.sample_rate = 48000;
  task_step_count = 0;
  task_child_handle = NULL;

  void *parent =
      ylc_play_pattern_start(0.0, spawn_child_cb, (void *)&task_step_count);
  assert(parent != NULL);

  process_scheduler_events(0);
  assert(task_step_count == 1);
  assert(task_child_handle != NULL);
  assert(scheduler_queue.size == 1);

  cancel_task(parent);
  process_scheduler_events(48000);
  assert(task_step_count == 1);
  assert(scheduler_queue.size == 0);
}

static void test_cancelled_parent_rejects_child(void) {
  reset_all();
  ctx.sample_rate = 48000;
  task_step_count = 0;
  task_child_handle = NULL;

  void *parent = ylc_play_pattern_start(0.0, spawn_after_cancel_cb,
                                        (void *)&task_step_count);
  assert(parent != NULL);

  process_scheduler_events(0);
  assert(task_step_count == 1);
  assert(task_child_handle == NULL);
  assert(scheduler_queue.size == 0);
}

/* ══════════════════════════════════════════════════════════════
   LAYER 2: Audio Instruction Processing (pre/post with mock nodes)
   ══════════════════════════════════════════════════════════════ */

static void test_pre_on_time_scalar(void) {
  reset_all();
  MockSynth *m = create_mock_synth(1);
  clear_inlet_buf(m, 0);

  audio_instruction msg = {.type = NODE_SET_SCALAR, .tick = 10};
  msg.payload.NODE_SET_SCALAR.target = &m->node;
  msg.payload.NODE_SET_SCALAR.input = 0;
  msg.payload.NODE_SET_SCALAR.value = 0.5;

  push_msg(&ctx.msg_queue, msg);

  int consumed = process_msg_queue_pre(0, BUF_SIZE, &ctx.msg_queue);
  assert(consumed == 1);

  double *buf = m->inlet_bufs[0];
  for (int i = 0; i < 10; i++) {
    assert(buf[i] == 0.0);
  }
  for (int i = 10; i < BUF_SIZE; i++) {
    assert(buf[i] == 0.5);
  }

  free(m);
}

static void test_post_on_time_scalar(void) {
  reset_all();
  MockSynth *m = create_mock_synth(1);
  clear_inlet_buf(m, 0);

  audio_instruction msg = {.type = NODE_SET_SCALAR, .tick = 10};
  msg.payload.NODE_SET_SCALAR.target = &m->node;
  msg.payload.NODE_SET_SCALAR.input = 0;
  msg.payload.NODE_SET_SCALAR.value = 0.5;

  push_msg(&ctx.msg_queue, msg);

  int consumed = process_msg_queue_pre(0, BUF_SIZE, &ctx.msg_queue);
  process_msg_queue_post(0, BUF_SIZE, &ctx.msg_queue, consumed);

  double *buf = m->inlet_bufs[0];
  for (int i = 0; i < BUF_SIZE; i++) {
    assert(buf[i] == 0.5);
  }

  free(m);
}

static void test_pre_late_message(void) {
  reset_all();
  MockSynth *m = create_mock_synth(1);
  clear_inlet_buf(m, 0);

  audio_instruction msg = {.type = NODE_SET_SCALAR, .tick = 50};
  msg.payload.NODE_SET_SCALAR.target = &m->node;
  msg.payload.NODE_SET_SCALAR.input = 0;
  msg.payload.NODE_SET_SCALAR.value = 0.9;

  push_msg(&ctx.msg_queue, msg);

  int consumed = process_msg_queue_pre(100, BUF_SIZE, &ctx.msg_queue);
  assert(consumed == 1);

  double *buf = m->inlet_bufs[0];
  for (int i = 0; i < BUF_SIZE; i++) {
    assert(buf[i] == 0.9);
  }

  free(m);
}

static void test_pre_early_message_deferred(void) {
  reset_all();
  MockSynth *m = create_mock_synth(1);
  clear_inlet_buf(m, 0);

  /* Message at tick 1000, current_tick 0, frame_count 256
     -> tick - current >= frame_count -> deferred locally */
  audio_instruction msg = {.type = NODE_SET_SCALAR, .tick = 1000};
  msg.payload.NODE_SET_SCALAR.target = &m->node;
  msg.payload.NODE_SET_SCALAR.input = 0;
  msg.payload.NODE_SET_SCALAR.value = 0.3;

  push_msg(&ctx.msg_queue, msg);

  int consumed = process_msg_queue_pre(0, BUF_SIZE, &ctx.msg_queue);
  assert(consumed == 1);

  /* Buffer should be untouched */
  double *buf = m->inlet_bufs[0];
  for (int i = 0; i < BUF_SIZE; i++) {
    assert(buf[i] == 0.0);
  }

  /* Message should be in the audio-thread-local deferred buffer */
  assert(num_deferred == 1);
  assert(deferred_msgs[0].tick == 1000);

  /* Process again at tick 1000 — deferred message should fire */
  clear_inlet_buf(m, 0);
  reset_msg_queue(&ctx.msg_queue);
  consumed = process_msg_queue_pre(1000, BUF_SIZE, &ctx.msg_queue);
  assert(consumed == 0);     /* nothing new in ring buffer */
  assert(num_deferred == 0); /* deferred was consumed */

  for (int i = 0; i < BUF_SIZE; i++) {
    assert(buf[i] == 0.3);
  }

  free(m);
}

static void test_pre_post_trig(void) {
  reset_all();
  MockSynth *m = create_mock_synth(1);
  clear_inlet_buf(m, 0);

  audio_instruction msg = {.type = NODE_SET_TRIG, .tick = 20};
  msg.payload.NODE_SET_TRIG.target = &m->node;
  msg.payload.NODE_SET_TRIG.input = 0;

  push_msg(&ctx.msg_queue, msg);

  int consumed = process_msg_queue_pre(0, BUF_SIZE, &ctx.msg_queue);
  assert(consumed == 1);

  double *buf = m->inlet_bufs[0];
  for (int i = 0; i < BUF_SIZE; i++) {
    if (i == 20) {
      assert(buf[i] == 1.0);
    } else {
      assert(buf[i] == 0.0);
    }
  }

  process_msg_queue_post(0, BUF_SIZE, &ctx.msg_queue, consumed);
  assert(buf[20] == 0.0);

  free(m);
}

static void test_pre_set_buffer(void) {
  reset_all();
  void *initial = (void *)1;
  void *replacement = (void *)2;
  struct {
    void *buffer;
  } state = {initial};
  Node node = {.state_size = sizeof(state), .state_ptr = &state};
  const int param = 3;

  node.buffer_param_mask = UINT64_C(1) << param;
  node.buffer_offsets[param] = 0;

  audio_instruction msg = {.type = NODE_SET_BUFFER, .tick = 0};
  msg.payload.NODE_SET_BUFFER.target = &node;
  msg.payload.NODE_SET_BUFFER.param = param;
  msg.payload.NODE_SET_BUFFER.value = replacement;
  push_msg(&ctx.msg_queue, msg);

  int consumed = process_msg_queue_pre(0, BUF_SIZE, &ctx.msg_queue);
  assert(consumed == 1);
  assert(state.buffer == replacement);
}

static void test_pre_pipe_input_sets_dependency(void) {
  reset_all();
  MockSynth *m = create_mock_synth(1);
  Node source = {
      .output = {.layout = 1, .size = BUF_SIZE, .buf = m->inlet_bufs[0]},
      .write_to_output = true,
  };

  audio_instruction msg = {.type = NODE_PIPE_INPUT, .tick = 25};
  msg.payload.NODE_PIPE_INPUT.target = &m->node;
  msg.payload.NODE_PIPE_INPUT.input = 0;
  msg.payload.NODE_PIPE_INPUT.value = &source;

  push_msg(&ctx.msg_queue, msg);

  int consumed = process_msg_queue_pre(10, BUF_SIZE, &ctx.msg_queue);
  assert(consumed == 1);
  assert(m->node.connections[0].source_node_index == (uint64_t)&source);
  assert(m->node.connections[0].input_index == 0);
  assert(source.frame_offset == 15);
  assert(source.write_to_output == false);

  free(m);
}

static void test_pre_multiple_messages_ordering(void) {
  reset_all();
  MockSynth *m = create_mock_synth(1);
  clear_inlet_buf(m, 0);

  audio_instruction msg1 = {.type = NODE_SET_SCALAR, .tick = 0};
  msg1.payload.NODE_SET_SCALAR.target = &m->node;
  msg1.payload.NODE_SET_SCALAR.input = 0;
  msg1.payload.NODE_SET_SCALAR.value = 0.5;

  audio_instruction msg2 = {.type = NODE_SET_SCALAR, .tick = 128};
  msg2.payload.NODE_SET_SCALAR.target = &m->node;
  msg2.payload.NODE_SET_SCALAR.input = 0;
  msg2.payload.NODE_SET_SCALAR.value = 0.8;

  push_msg(&ctx.msg_queue, msg1);
  push_msg(&ctx.msg_queue, msg2);

  int consumed = process_msg_queue_pre(0, BUF_SIZE, &ctx.msg_queue);
  assert(consumed == 2);

  double *buf = m->inlet_bufs[0];
  for (int i = 0; i < 128; i++) {
    assert(buf[i] == 0.5);
  }
  for (int i = 128; i < BUF_SIZE; i++) {
    assert(buf[i] == 0.8);
  }

  free(m);
}

static void test_pre_post_full_buffer_coverage(void) {
  reset_all();
  MockSynth *m = create_mock_synth(1);

  int offsets[] = {0, 1, BUF_SIZE / 4, BUF_SIZE / 2, BUF_SIZE - 1};
  int noffsets = sizeof(offsets) / sizeof(offsets[0]);

  for (int t = 0; t < noffsets; t++) {
    int offset = offsets[t];
    clear_inlet_buf(m, 0);
    reset_msg_queue(&ctx.msg_queue);
    reset_deferred();

    audio_instruction msg = {.type = NODE_SET_SCALAR, .tick = (uint64_t)offset};
    msg.payload.NODE_SET_SCALAR.target = &m->node;
    msg.payload.NODE_SET_SCALAR.input = 0;
    msg.payload.NODE_SET_SCALAR.value = 1.0;

    push_msg(&ctx.msg_queue, msg);

    int consumed = process_msg_queue_pre(0, BUF_SIZE, &ctx.msg_queue);
    process_msg_queue_post(0, BUF_SIZE, &ctx.msg_queue, consumed);

    double *buf = m->inlet_bufs[0];
    for (int i = 0; i < BUF_SIZE; i++) {
      if (buf[i] != 1.0) {
        fprintf(stderr, "FAIL: offset=%d, buf[%d] = %f (expected 1.0)\n",
                offset, i, buf[i]);
        assert(0);
      }
    }
  }

  free(m);
}

static void test_cancel_task_audio_events(void) {
  reset_all();
  MockSynth *m = create_mock_synth(1);
  void *task = (void *)(uintptr_t)1;

  audio_instruction before = {
      .type = NODE_SET_SCALAR, .tick = 10, .task = task};
  before.payload.NODE_SET_SCALAR.target = &m->node;
  before.payload.NODE_SET_SCALAR.input = 0;
  before.payload.NODE_SET_SCALAR.value = 0.25;

  audio_instruction after = {
      .type = NODE_SET_SCALAR, .tick = 20, .task = task};
  after.payload.NODE_SET_SCALAR.target = &m->node;
  after.payload.NODE_SET_SCALAR.input = 0;
  after.payload.NODE_SET_SCALAR.value = 0.75;

  push_msg(&ctx.msg_queue, before);
  push_msg(&ctx.msg_queue, after);
  cancel_audio_task(&ctx.msg_queue, task, 15);

  process_audio_events_pre(0, BUF_SIZE, &ctx.msg_queue);
  process_audio_events_post();

  for (int i = 0; i < BUF_SIZE; i++) {
    assert(m->inlet_bufs[0][i] == 0.25);
  }

  free(m);
}

static void enqueue_task_audio(void *userdata, uint64_t tick) {
  MockSynth *m = userdata;
  audio_instruction msg = {.type = NODE_SET_SCALAR, .tick = tick + 10};
  msg.payload.NODE_SET_SCALAR.target = &m->node;
  msg.payload.NODE_SET_SCALAR.input = 0;
  msg.payload.NODE_SET_SCALAR.value = 0.75;
  push_msg(&ctx.msg_queue, msg);
}

static void test_cancel_task_tags_audio_events(void) {
  reset_all();
  MockSynth *m = create_mock_synth(1);
  void *handle = ylc_play_pattern_start(0.0, enqueue_task_audio, m);
  assert(handle != NULL);

  process_scheduler_events(0);
  cancel_task(handle);
  cancel_task(handle);
  assert(ctx.msg_queue.num_msgs == 2);
  process_audio_events_pre(0, BUF_SIZE, &ctx.msg_queue);
  process_audio_events_post();

  for (int i = 0; i < BUF_SIZE; i++) {
    assert(m->inlet_bufs[0][i] == 0.0);
  }

  free(m);
}

/* ══════════════════════════════════════════════════════════════
   LAYER 3: End-to-end scheduler → audio instruction tests
   ══════════════════════════════════════════════════════════════ */

typedef struct close_payload {
  NodeRef target;
  int gate_input;
} close_payload;

static void close_gate(close_payload *p, uint64_t tick) {
  push_msg(&ctx.msg_queue,
           (audio_instruction){NODE_SET_SCALAR,
                               tick,
                               {.NODE_SET_SCALAR = {.target = p->target,
                                                    .input = p->gate_input,
                                                    .value = 0.}}});
  free(p);
}

static void test_schedule_close_gate(void) {
  reset_all();
  ctx.sample_rate = 48000;

  MockSynth *m = create_mock_synth(2);
  uint64_t note_on_tick = 1000;
  double dur = 0.5; /* 0.5s = 24000 samples */
  int gate_in = 1;

  /* Schedule the close_gate event, same as play_node_dur does */
  close_payload *cp = malloc(sizeof(close_payload));
  *cp = (close_payload){.target = &m->node, .gate_input = gate_in};
  schedule_event(note_on_tick, dur, (SchedulerCallback)close_gate, cp);

  /* Expected fire tick: 1000 + 24000 = 25000 */
  assert(scheduler_queue.size == 1);
  assert(scheduler_queue.events[0].tick == 25000);

  /* Too early — nothing should fire */
  process_scheduler_events(20000);
  assert(ctx.msg_queue.num_msgs == 0);

  /* Advance past the target tick — close_gate fires, pushes to queue */
  process_scheduler_events(25000);
  assert(ctx.msg_queue.num_msgs == 1);

  audio_instruction out = pop_msg(&ctx.msg_queue);
  assert(out.type == NODE_SET_SCALAR);
  assert(out.tick == 25000);
  assert(out.payload.NODE_SET_SCALAR.target == &m->node);
  assert(out.payload.NODE_SET_SCALAR.input == gate_in);
  assert(out.payload.NODE_SET_SCALAR.value == 0.0);

  assert(scheduler_queue.size == 0);
  free(m);
}

static void test_audio_offset_queue(void) {
  reset_all();
  const int compensation = 1981;
  const uint64_t tick = 100;
  assert(set_audio_offset(compensation) == 0);

  for (int type = NODE_ADD; type < AUDIO_CANCEL_TASK; type++) {
    push_msg(&ctx.msg_queue, (audio_instruction){.type = type, .tick = tick});
    assert(pop_msg(&ctx.msg_queue).tick == tick + compensation);
  }

  void *task = (void *)(uintptr_t)1;
  cancel_audio_task(&ctx.msg_queue, task, tick);
  assert(pop_msg(&ctx.msg_queue).tick == tick);

  assert(set_audio_offset(-1) == -1);
  push_msg(&ctx.msg_queue,
           (audio_instruction){.type = NODE_ADD, .tick = tick});
  assert(set_audio_offset(0) == 0);
  assert(pop_msg(&ctx.msg_queue).tick == tick + compensation);
  push_msg(&ctx.msg_queue,
           (audio_instruction){.type = NODE_ADD, .tick = tick});
  assert(pop_msg(&ctx.msg_queue).tick == tick);

  assert(set_audio_offset(compensation) == 0);
  push_msg(&ctx.msg_queue,
           (audio_instruction){.type = NODE_ADD, .tick = UINT64_MAX - 1});
  assert(pop_msg(&ctx.msg_queue).tick == UINT64_MAX);
  assert(set_audio_offset(0) == 0);
}

static void test_audio_offset_scheduler(void) {
  reset_all();
  ctx.sample_rate = 48000;
  const int compensation = 1981;
  const uint64_t tick = 1000;
  const uint64_t duration = 24000;
  MockSynth *m = create_mock_synth(1);
  assert(set_audio_offset(compensation) == 0);

  close_payload *cp = malloc(sizeof(close_payload));
  *cp = (close_payload){.target = &m->node, .gate_input = 0};
  schedule_event(tick, 0.5, (SchedulerCallback)close_gate, cp);
  assert(scheduler_queue.events[0].tick == tick + duration);
  process_scheduler_events(tick + duration);
  assert(pop_msg(&ctx.msg_queue).tick == tick + duration + compensation);
  assert(set_audio_offset(0) == 0);
  free(m);
}

static void test_audio_offset_render(void) {
  reset_all();
  MockSynth *m = create_mock_synth(1);
  clear_inlet_buf(m, 0);
  const int compensation = BUF_SIZE + 17;
  const uint64_t tick = 10;
  assert(set_audio_offset(compensation) == 0);

  audio_instruction msg = {.type = NODE_SET_SCALAR, .tick = tick};
  msg.payload.NODE_SET_SCALAR.target = &m->node;
  msg.payload.NODE_SET_SCALAR.value = 0.5;
  push_msg(&ctx.msg_queue, msg);
  assert(set_audio_offset(0) == 0);

  process_audio_events_pre(0, BUF_SIZE, &ctx.msg_queue);
  process_audio_events_post();
  for (int i = 0; i < BUF_SIZE; i++) {
    assert(m->inlet_bufs[0][i] == 0.0);
  }

  process_audio_events_pre(BUF_SIZE, BUF_SIZE, &ctx.msg_queue);
  for (int i = 0; i < BUF_SIZE; i++) {
    int onset = (int)tick + compensation - BUF_SIZE;
    assert(m->inlet_bufs[0][i] == (i < onset ? 0.0 : 0.5));
  }
  process_audio_events_post();
  free(m);
}

static void test_audio_offset_cancel(void) {
  reset_all();
  MockSynth *m = create_mock_synth(1);
  clear_inlet_buf(m, 0);
  const int compensation = BUF_SIZE + 17;
  void *task = (void *)(uintptr_t)1;
  assert(set_audio_offset(compensation) == 0);

  audio_instruction msg = {
      .type = NODE_SET_SCALAR, .tick = 10, .task = task};
  msg.payload.NODE_SET_SCALAR.target = &m->node;
  msg.payload.NODE_SET_SCALAR.value = 0.5;
  push_msg(&ctx.msg_queue, msg);
  cancel_audio_task(&ctx.msg_queue, task, 20);
  assert(set_audio_offset(0) == 0);

  process_audio_events_pre(0, BUF_SIZE, &ctx.msg_queue);
  process_audio_events_post();
  process_audio_events_pre(BUF_SIZE, BUF_SIZE, &ctx.msg_queue);
  process_audio_events_post();
  for (int i = 0; i < BUF_SIZE; i++) {
    assert(m->inlet_bufs[0][i] == 0.0);
  }
  free(m);
}

typedef struct {
  int steps;
  uint64_t ticks[3];
} MuteProbe;

static void muted_pattern_cb(void *userdata, uint64_t tick) {
  MuteProbe *probe = userdata;
  probe->ticks[probe->steps++] = tick;
  push_msg(&ctx.msg_queue, (audio_instruction){.type = NODE_SET_TRIG, .tick = tick});
  if (probe->steps < 3) {
    ylc_schedule_current_task_event(tick, 1.);
    return;
  }
  ylc_complete_current_task();
}

static void test_task_mute_keeps_time(void) {
  reset_all();
  MuteProbe drums = {0};
  MuteProbe hats = {0};
  void *drum_task = ylc_play_pattern_start(0., muted_pattern_cb, &drums);
  void *hat_task = ylc_play_pattern_start(0., muted_pattern_cb, &hats);
  mute_task(drum_task);
  process_scheduler_events(0);
  assert(drums.steps == 1 && hats.steps == 1);
  assert(atomic_load(&ctx.msg_queue.num_msgs) == 1);
  assert(pop_msg(&ctx.msg_queue).task == hat_task);

  unmute_task(drum_task);
  mute_task(hat_task);
  process_scheduler_events(48000);
  assert(drums.steps == 2 && drums.ticks[1] == 48000);
  assert(hats.steps == 2 && hats.ticks[1] == 48000);
  assert(atomic_load(&ctx.msg_queue.num_msgs) == 1);
  assert(pop_msg(&ctx.msg_queue).task == drum_task);

  mute_task(drum_task);
  process_scheduler_events(96000);
  assert(drums.steps == 3 && drums.ticks[2] == 96000);
  assert(hats.steps == 3 && hats.ticks[2] == 96000);
  assert(atomic_load(&ctx.msg_queue.num_msgs) == 0);
  assert(find_task(drum_task)->completed);
}

static void test_task_mute_inherits(void) {
  reset_all();
  int userdata = 0;
  SchedulerTask *parent = create_task(NULL, &userdata, NULL);
  current_task = parent;
  void *child = ylc_play_pattern_start(0., complete_only_cb, &userdata);
  current_task = NULL;
  mute_task(parent);
  assert(task_is_muted(child));
  unmute_task(child);
  assert(task_is_muted(child));
  mute_task(child);
  unmute_task(parent);
  assert(task_is_muted(child));
  unmute_task(child);
  assert(!task_is_muted(child));
  mute_task(NULL);
  unmute_task((void *)(uintptr_t)1);
  assert(!task_is_muted(NULL));
}

static void test_task_mute_messages(void) {
  reset_all();
  int userdata = 0;
  SchedulerTask *task = create_task(NULL, &userdata, NULL);
  current_task = task;
  mute_task(task);
  const int blocked[] = {NODE_ADD,       NODE_ADD_BEFORE, NODE_SET_SCALAR,
                         NODE_SET_BUFFER, NODE_SET_TRIG,  NODE_SET_INPUT,
                         NODE_PIPE_INPUT, NODE_MIX_INPUT};
  for (int i = 0; i < sizeof(blocked) / sizeof(blocked[0]); i++) {
    push_msg(&ctx.msg_queue, (audio_instruction){.type = blocked[i]});
  }
  assert(atomic_load(&ctx.msg_queue.num_msgs) == 0);

  // Cleanup and callbacks without task ownership must still reach audio.
  push_msg(&ctx.msg_queue, (audio_instruction){.type = NODE_REMOVE});
  cancel_audio_task(&ctx.msg_queue, task, 0);
  current_task = NULL;
  push_msg(&ctx.msg_queue, (audio_instruction){.type = NODE_SET_SCALAR});
  assert(atomic_load(&ctx.msg_queue.num_msgs) == 3);
  assert(pop_msg(&ctx.msg_queue).type == NODE_REMOVE);
  assert(pop_msg(&ctx.msg_queue).type == AUDIO_CANCEL_TASK);
  assert(pop_msg(&ctx.msg_queue).type == NODE_SET_SCALAR);
}

/* ══════════════════════════════════════════════════════════════
   Main
   ══════════════════════════════════════════════════════════════ */

int main(void) {
  init_heap(&scheduler_queue);

  printf("\n=== Layer 1: EventHeap ===\n");
  RUN_TEST(test_heap_insert_pop_order);
  RUN_TEST(test_heap_pop_empty);
  RUN_TEST(test_heap_duplicate_ticks);
  RUN_TEST(test_heap_equal_dispatch_order);
  RUN_TEST(test_heap_single_element);
  RUN_TEST(test_heap_grow_past_capacity);
  RUN_TEST(test_heap_large_batch);
  RUN_TEST(test_heap_interleaved_push_pop);

  printf("\n=== Layer 1: audio_instructions_queue ===\n");
  RUN_TEST(test_queue_push_pop_single);
  RUN_TEST(test_queue_fill_to_capacity);
  RUN_TEST(test_queue_wraparound);
  RUN_TEST(test_queue_num_msgs_tracking);
  RUN_TEST(test_queue_thread_safety);

  printf("\n=== Layer 1.5: Scheduler Logic ===\n");
  RUN_TEST(test_scheduler_fds_init);
  RUN_TEST(test_process_events_fires_due);
  RUN_TEST(test_process_events_none_due);
  RUN_TEST(test_process_events_reschedule);
  RUN_TEST(test_defer_quant_alignment);
  RUN_TEST(test_schedule_event_conversion);
  RUN_TEST(test_fractional_task_delay);
  RUN_TEST(test_task_lookahead_tick);
  RUN_TEST(test_zero_tick_stays_fixed);
  RUN_TEST(test_fork_uses_logical_tick);
  RUN_TEST(test_play_pattern_cancel_returned_handle);
  RUN_TEST(test_play_pattern_cancel_parent_cancels_child);
  RUN_TEST(test_cancelled_parent_rejects_child);
  RUN_TEST(test_task_mute_keeps_time);
  RUN_TEST(test_task_mute_inherits);
  RUN_TEST(test_task_mute_messages);

  printf("\n=== Layer 2: Audio Instruction Processing ===\n");
  RUN_TEST(test_pre_on_time_scalar);
  RUN_TEST(test_post_on_time_scalar);
  RUN_TEST(test_pre_late_message);
  RUN_TEST(test_pre_early_message_deferred);
  RUN_TEST(test_pre_post_trig);
  RUN_TEST(test_pre_set_buffer);
  RUN_TEST(test_pre_pipe_input_sets_dependency);
  RUN_TEST(test_pre_multiple_messages_ordering);
  RUN_TEST(test_pre_post_full_buffer_coverage);
  RUN_TEST(test_cancel_task_audio_events);
  RUN_TEST(test_cancel_task_tags_audio_events);

  printf("\n=== Layer 3: Scheduler → Audio Instructions ===\n");
  RUN_TEST(test_schedule_close_gate);
  RUN_TEST(test_audio_offset_queue);
  RUN_TEST(test_audio_offset_scheduler);
  RUN_TEST(test_audio_offset_render);
  RUN_TEST(test_audio_offset_cancel);

  printf("\n%d/%d tests passed.\n\n", tests_passed, tests_run);
  return tests_passed == tests_run ? 0 : 1;
}
