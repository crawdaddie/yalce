/*
 * Scheduler invariant suite.
 *
 * Encodes observable guarantees of the scheduler and audio event pipeline:
 * heap/dispatch ordering, task lifecycle, lookahead, mute/cancel semantics,
 * instruction queue behaviour and the real scheduler thread wake path.
 *
 * Build: make -C engine test
 *
 * Includes implementation files directly so deterministic tests can drive the
 * scheduler loop single-threaded.
 */

#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "../audio_instructions.h"
#include "../common.h"
#include "../ctx.h"
#include "../node.h"

Ctx ctx;

static int test_sample_rate = 48000;

int ctx_sample_rate(void) { return test_sample_rate; }
double ctx_spf(void) { return 1.0 / (double)test_sample_rate; }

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

#include "../scheduling.c"
#include "../audio_instructions.c"

static int tests_run;
static int tests_passed;

#define RUN_TEST(fn)                                                           \
  do {                                                                         \
    tests_run++;                                                               \
    printf("  %-52s ", #fn);                                                   \
    fflush(stdout);                                                            \
    fn();                                                                      \
    tests_passed++;                                                            \
    printf("OK\n");                                                            \
  } while (0)

static int event_count;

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
  scheduler_queue.size = 0;
  next_event_sequence = 0;
  reset_tasks();

  memset(&ctx.msg_queue, 0, sizeof(ctx.msg_queue));
  num_deferred = 0;
  event_heap_size = 0;
  active_event_count = 0;
  cancellation_count = 0;
  event_sequence = 0;
  atomic_store(&audio_offset, 0);

  event_count = 0;
  atomic_store(&global_sample_position, 0);
  test_sample_rate = 48000;
  sched_now = 0;
  cur_tick = 0;
  in_callback = false;
}

/* Single-threaded equivalent of one scheduler wake at `now`. */
static void process_at(uint64_t now) {
  sched_now = now;
  for (;;) {
    pthread_mutex_lock(&scheduler_mutex);
    int count = collect_due_events(now);
    pthread_mutex_unlock(&scheduler_mutex);
    if (count == 0) {
      break;
    }
    fire_events(count);
  }
}

typedef struct {
  int id;
  int fired;
  uint64_t tick;
  uint64_t tl_tick;
} EventRec;

static int event_order[64];
static uint64_t event_ticks[64];

static void log_cb(void *userdata, uint64_t tick) {
  EventRec *rec = userdata;
  if (event_count < 64) {
    event_order[event_count] = rec->id;
    event_ticks[event_count] = tick;
  }
  event_count++;
  rec->fired++;
  rec->tick = tick;
  rec->tl_tick = get_tl_tick();
}

typedef struct {
  int steps;
  int max_steps;
  int emit_audio;
  int completed;
  double delay_seconds;
  uint64_t ticks[32];
  uint64_t tl_ticks[32];
} TaskProbe;

static void reschedule_cb(void *userdata, uint64_t tick) {
  TaskProbe *probe = userdata;
  int slot = probe->steps++;
  probe->ticks[slot] = tick;
  probe->tl_ticks[slot] = get_tl_tick();

  if (probe->emit_audio) {
    push_msg(&ctx.msg_queue, (audio_instruction){.type = NODE_SET_SCALAR,
                                                 .tick = tick});
  }

  if (probe->steps < probe->max_steps) {
    assert(ylc_schedule_current_task_event(tick, probe->delay_seconds) != NULL);
    return;
  }

  ylc_complete_current_task();
  probe->completed = 1;
}

static void finish_cb(void *userdata, uint64_t tick) {
  EventRec *rec = userdata;
  if (event_count < 64) {
    event_order[event_count] = rec->id;
    event_ticks[event_count] = tick;
  }
  event_count++;
  rec->fired++;
  rec->tick = tick;
  ylc_complete_current_task();
}

typedef struct {
  Node node;
  Node inlet_nodes[MAX_INPUTS];
  double inlet_bufs[MAX_INPUTS][BUF_SIZE];
} MockSynth;

static MockSynth *create_mock_synth(int num_inlets) {
  MockSynth *mock = calloc(1, sizeof(*mock));
  assert(mock != NULL);

  mock->node.num_inputs = num_inlets;
  for (int i = 0; i < num_inlets; i++) {
    mock->inlet_nodes[i].output.buf = mock->inlet_bufs[i];
    mock->inlet_nodes[i].output.layout = 1;
    mock->inlet_nodes[i].output.size = BUF_SIZE;
    mock->node.connections[i].input_index = i;
    mock->node.connections[i].source_node_index = (uint64_t)&mock->inlet_nodes[i];
  }
  return mock;
}

static void set_scalar_msg(audio_instruction *msg, Node *node, int input,
                           double value, uint64_t tick, void *task) {
  *msg = (audio_instruction){
      .type = NODE_SET_SCALAR,
      .tick = tick,
      .task = task,
      .payload.NODE_SET_SCALAR = {.target = node, .input = input,
                                  .value = value},
  };
}

/* ── Event heap and dispatch guarantees ───────────────────── */

static void test_heap_fires_in_dispatch_then_fifo_order(void) {
  reset_all();
  EventRec a = {.id = 1}, b = {.id = 2}, c = {.id = 3};

  push_event(log_cb, &a, 300, 0);
  push_event(log_cb, &b, 100, 0);
  push_event(log_cb, &c, 100, 0);

  process_at(300);

  assert(event_count == 3);
  assert(event_order[0] == 2);
  assert(event_order[1] == 3);
  assert(event_order[2] == 1);
  assert(event_ticks[0] == 100);
  assert(event_ticks[1] == 100);
  assert(event_ticks[2] == 300);
}

static void test_event_fires_at_exact_tick_no_duplicates(void) {
  reset_all();
  EventRec rec = {.id = 7};

  push_event(log_cb, &rec, 100, 0);

  process_at(99);
  assert(rec.fired == 0);
  assert(scheduler_queue.size == 1);

  process_at(100);
  assert(rec.fired == 1);
  assert(rec.tick == 100);

  process_at(100);
  process_at(1000);
  assert(rec.fired == 1);
  assert(scheduler_queue.size == 0);
}

static void cb_observes_fixed_tick(void *userdata, uint64_t tick) {
  TaskProbe *probe = userdata;
  assert(tick == 100);
  assert(get_tl_tick() == 100);
  assert(get_current_sample() == 500);

  atomic_store(&global_sample_position, 777);
  assert(get_tl_tick() == 100);

  probe->ticks[0] = tick;
  probe->steps++;
}

static void test_callback_clock_is_logical_tick(void) {
  reset_all();
  TaskProbe probe = {0};
  atomic_store(&global_sample_position, 500);

  push_event(cb_observes_fixed_tick, &probe, 100, 0);
  process_at(100);

  assert(probe.steps == 1);
  assert(probe.ticks[0] == 100);
  assert(get_tl_tick() == 777);
  assert(get_current_sample() == 777);
}

typedef struct {
  int remaining;
  int fired;
  uint64_t ticks[8];
} ChainProbe;

static void chain_cb(void *userdata, uint64_t tick) {
  ChainProbe *probe = userdata;
  probe->ticks[probe->fired++] = tick;
  if (--probe->remaining > 0) {
    push_event(chain_cb, probe, 0, tick);
  }
}

static void test_callbacks_enqueue_same_wake_chain(void) {
  reset_all();
  ChainProbe probe = {.remaining = 4};

  push_event(chain_cb, &probe, 100, 0);
  process_at(100);

  assert(probe.fired == 4);
  for (int i = 0; i < 4; i++) {
    assert(probe.ticks[i] == 100);
  }
  assert(scheduler_queue.size == 0);
}

static void test_delay_conversion_tracks_sample_rate(void) {
  reset_all();
  test_sample_rate = 44100;

  int dummy = 0;
  assert(schedule_event(100, 0.25, log_cb, &dummy) == &dummy);
  assert(scheduler_queue.events[0].tick == 100 + 11025);

  reset_all();
  test_sample_rate = 44100;
  schedule_event(100, 0.0, log_cb, &dummy);
  assert(scheduler_queue.events[0].tick == 100);

  reset_all();
  test_sample_rate = 44100;
  schedule_event(100, -1.0, log_cb, &dummy);
  assert(scheduler_queue.events[0].tick == 100);

  reset_all();
  test_sample_rate = 44100;
  schedule_event(100, 1.9 / 44100.0, log_cb, &dummy);
  assert(scheduler_queue.events[0].tick == 101);
}

static void test_schedule_event_requires_userdata(void) {
  reset_all();

  assert(schedule_event(0, 1.0, log_cb, NULL) == NULL);
  assert(scheduler_queue.size == 0);

  int dummy = 0;
  assert(schedule_event(0, 1.0, log_cb, &dummy) == &dummy);
  assert(scheduler_queue.size == 1);
}

static void test_defer_quant_aligns_to_next_boundary(void) {
  const uint64_t q = 24000;

  reset_all();
  atomic_store(&global_sample_position, 0);
  defer_quant(0.5, (DeferQuantCallback)log_cb);
  assert(scheduler_queue.events[0].tick == q);

  reset_all();
  atomic_store(&global_sample_position, 1000);
  defer_quant(0.5, (DeferQuantCallback)log_cb);
  assert(scheduler_queue.events[0].tick == q);

  reset_all();
  atomic_store(&global_sample_position, q);
  defer_quant(0.5, (DeferQuantCallback)log_cb);
  assert(scheduler_queue.events[0].tick == 2 * q);
}

/* ── Task lifecycle, lookahead, cancel ────────────────────── */

static void test_task_reschedule_ticks_and_completion(void) {
  reset_all();
  TaskProbe probe = {.max_steps = 3, .delay_seconds = 1.0};

  void *handle = ylc_play_pattern_start(0.0, reschedule_cb, &probe);
  assert(handle != NULL);

  process_at(0);
  assert(probe.steps == 1);
  assert(probe.ticks[0] == 0);
  assert(scheduler_queue.size == 1);
  assert(scheduler_queue.events[0].tick == 48000);
  assert(scheduler_queue.events[0].dispatch_tick ==
         48000 - BUF_SIZE * SCHEDULER_LOOKAHEAD_SUBBLOCKS);

  const uint64_t lookahead = BUF_SIZE * SCHEDULER_LOOKAHEAD_SUBBLOCKS;
  process_at(48000 - lookahead - 1);
  assert(probe.steps == 1);

  process_at(48000 - lookahead);
  assert(probe.steps == 2);
  assert(probe.ticks[1] == 48000);
  assert(scheduler_queue.size == 1);
  assert(scheduler_queue.events[0].tick == 96000);
  assert(scheduler_queue.events[0].dispatch_tick == 96000 - lookahead);

  process_at(96000 - lookahead);
  assert(probe.steps == 3);
  assert(probe.ticks[2] == 96000);
  assert(probe.completed == 1);
  assert(find_task(handle)->completed);
  assert(scheduler_queue.size == 0);
}

static void test_task_fractional_delays_no_drift(void) {
  reset_all();
  TaskProbe probe = {.max_steps = 7, .delay_seconds = 1.5 / 48000.0};

  assert(ylc_play_pattern_start(0.0, reschedule_cb, &probe) != NULL);
  process_at(0);

  const uint64_t expected[7] = {0, 1, 3, 4, 6, 7, 9};
  assert(probe.steps == 7);
  assert(probe.completed == 1);
  for (int i = 0; i < 7; i++) {
    assert(probe.ticks[i] == expected[i]);
  }
  assert(scheduler_queue.size == 0);
}

static void test_task_quant_start_alignment(void) {
  reset_all();
  TaskProbe probe = {.max_steps = 1};
  atomic_store(&global_sample_position, 0);

  assert(ylc_play_pattern_start(0.5, reschedule_cb, &probe) != NULL);
  assert(scheduler_queue.size == 1);
  assert(scheduler_queue.events[0].tick == 24000);

  const uint64_t lookahead = BUF_SIZE * SCHEDULER_LOOKAHEAD_SUBBLOCKS;
  process_at(24000 - lookahead - 1);
  assert(probe.steps == 0);
  process_at(24000 - lookahead);
  assert(probe.steps == 1);
  assert(probe.ticks[0] == 24000);
  assert(probe.completed == 1);

  reset_all();
  TaskProbe aligned = {.max_steps = 1};
  atomic_store(&global_sample_position, 24000);
  assert(ylc_play_pattern_start(0.5, reschedule_cb, &aligned) != NULL);
  assert(scheduler_queue.events[0].tick == 48000);
  const uint64_t aligned_lookahead =
      BUF_SIZE * SCHEDULER_LOOKAHEAD_SUBBLOCKS;
  process_at(48000 - aligned_lookahead);
  assert(aligned.steps == 1);
  assert(aligned.ticks[0] == 48000);
}

static void test_task_lookahead_early_dispatch_keeps_tick(void) {
  reset_all();
  TaskProbe probe = {.max_steps = 2, .delay_seconds = 10000.0 / 48000.0};

  assert(ylc_play_pattern_start(0.0, reschedule_cb, &probe) != NULL);
  process_at(0);
  assert(probe.steps == 1);
  assert(probe.ticks[0] == 0);
  assert(scheduler_queue.size == 1);
  assert(scheduler_queue.events[0].tick == 10000);
  assert(scheduler_queue.events[0].dispatch_tick ==
         10000 - BUF_SIZE * SCHEDULER_LOOKAHEAD_SUBBLOCKS);

  const uint64_t lookahead = BUF_SIZE * SCHEDULER_LOOKAHEAD_SUBBLOCKS;
  process_at(10000 - lookahead - 1);
  assert(probe.steps == 1);

  process_at(10000 - lookahead);
  assert(probe.steps == 2);
  assert(probe.ticks[1] == 10000);
  assert(probe.tl_ticks[1] == 10000);
  assert(probe.completed == 1);

  /* Delay equal to the lookahead horizon dispatches immediately. */
  reset_all();
  TaskProbe boundary = {.max_steps = 2};
  boundary.delay_seconds =
      (double)(BUF_SIZE * SCHEDULER_LOOKAHEAD_SUBBLOCKS) / 48000.0;
  assert(ylc_play_pattern_start(0.0, reschedule_cb, &boundary) != NULL);
  process_at(0);
  assert(boundary.steps == 2);
  assert(boundary.ticks[0] == 0);
  assert(boundary.ticks[1] == BUF_SIZE * SCHEDULER_LOOKAHEAD_SUBBLOCKS);
  assert(boundary.completed == 1);
}

static int fork_child_steps;
static uint64_t fork_child_tick;

static void fork_child_cb(void *userdata, uint64_t tick) {
  (void)userdata;
  fork_child_steps++;
  fork_child_tick = tick;
  ylc_complete_current_task();
}

static void fork_parent_cb(void *userdata, uint64_t tick) {
  TaskProbe *probe = userdata;
  probe->ticks[probe->steps++] = tick;
  if (probe->steps == 1) {
    ylc_schedule_current_task_event(tick, 1.0);
    return;
  }

  assert(ylc_play_pattern_start(0.0, fork_child_cb, probe) != NULL);
  ylc_complete_current_task();
}

static void test_task_fork_inherits_logical_tick(void) {
  reset_all();
  fork_child_steps = 0;
  fork_child_tick = 0;
  TaskProbe probe = {0};

  void *parent = ylc_play_pattern_start(0.0, fork_parent_cb, &probe);
  assert(parent != NULL);
  process_at(0);
  assert(probe.steps == 1);

  const uint64_t lookahead = BUF_SIZE * SCHEDULER_LOOKAHEAD_SUBBLOCKS;
  atomic_store(&global_sample_position, 48000 - lookahead);
  process_at(48000 - lookahead);

  assert(probe.steps == 2);
  assert(probe.ticks[1] == 48000);
  assert(fork_child_steps == 1);
  assert(fork_child_tick == 48000);
  assert(get_current_sample() == 48000 - lookahead);
}

static void test_cancel_is_recursive_idempotent_and_isolated(void) {
  reset_all();
  EventRec parent = {.id = 1}, child_a = {.id = 2};
  EventRec grandchild = {.id = 3}, child_b = {.id = 4};

  void *parent_h = ylc_play_pattern_start(0.0, finish_cb, &parent);
  assert(parent_h != NULL);
  current_task = (SchedulerTask *)parent_h;

  void *child_a_h = ylc_play_pattern_start(0.0, finish_cb, &child_a);
  assert(child_a_h != NULL);
  current_task = (SchedulerTask *)child_a_h;
  void *grand_h = ylc_play_pattern_start(0.0, finish_cb, &grandchild);
  assert(grand_h != NULL);

  current_task = (SchedulerTask *)parent_h;
  void *child_b_h = ylc_play_pattern_start(0.0, finish_cb, &child_b);
  assert(child_b_h != NULL);
  current_task = NULL;

  cancel_task(child_a_h);
  assert(atomic_load(&ctx.msg_queue.num_msgs) == 2);
  cancel_task(child_a_h);
  assert(atomic_load(&ctx.msg_queue.num_msgs) == 2);

  process_at(0);
  assert(event_count == 2);
  assert(event_order[0] == 1);
  assert(event_order[1] == 4);
  assert(((SchedulerTask *)parent_h)->cancelled == false);
  assert(((SchedulerTask *)child_a_h)->cancelled == true);
  assert(((SchedulerTask *)grand_h)->cancelled == true);
  assert(((SchedulerTask *)child_b_h)->cancelled == false);

  for (int i = 0; i < 2; i++) {
    audio_instruction cancel = pop_msg(&ctx.msg_queue);
    assert(cancel.type == AUDIO_CANCEL_TASK);
    void *target = cancel.payload.AUDIO_CANCEL_TASK.task;
    assert(target == child_a_h || target == grand_h);
  }
  assert(atomic_load(&ctx.msg_queue.num_msgs) == 0);
}

static void complete_then_schedule_cb(void *userdata, uint64_t tick) {
  TaskProbe *probe = userdata;
  probe->steps++;
  probe->ticks[0] = tick;
  ylc_complete_current_task();
  void *result = ylc_schedule_current_task_event(tick, 1.0);
  assert(result == current_task);
}

static void test_invalid_or_completed_operations_noops(void) {
  reset_all();
  int dummy = 0;

  assert(!task_is_muted(NULL));
  mute_task(NULL);
  unmute_task((void *)(uintptr_t)1);
  cancel_task(NULL);
  cancel_task((void *)(uintptr_t)1);
  ylc_complete_current_task();
  assert(atomic_load(&ctx.msg_queue.num_msgs) == 0);
  assert(ylc_schedule_current_task_event(0, 1.0) == NULL);

  assert(ylc_play_pattern_start(0.0, NULL, &dummy) == NULL);
  assert(ylc_play_pattern_start(0.0, finish_cb, NULL) == NULL);
  assert(scheduler_queue.size == 0);

  TaskProbe probe = {0};
  void *handle = ylc_play_pattern_start(0.0, complete_then_schedule_cb, &probe);
  assert(handle != NULL);
  process_at(0);
  assert(probe.steps == 1);
  assert(find_task(handle)->completed);
  assert(atomic_load(&ctx.msg_queue.num_msgs) == 0);
  assert(scheduler_queue.size == 0);
}

/* ── Mute guarantees ──────────────────────────────────────── */

static void test_mute_inheritance_chain_and_restore(void) {
  reset_all();
  EventRec p = {.id = 1}, c = {.id = 2}, g = {.id = 3};

  void *parent = ylc_play_pattern_start(0.0, finish_cb, &p);
  assert(parent != NULL);
  current_task = (SchedulerTask *)parent;
  void *child = ylc_play_pattern_start(0.0, finish_cb, &c);
  assert(child != NULL);
  current_task = (SchedulerTask *)child;
  void *grandchild = ylc_play_pattern_start(0.0, finish_cb, &g);
  assert(grandchild != NULL);
  current_task = NULL;

  mute_task(parent);
  assert(task_is_muted(parent));
  assert(task_is_muted(child));
  assert(task_is_muted(grandchild));

  /* A child cannot clear an ancestor gate. */
  unmute_task(grandchild);
  assert(task_is_muted(grandchild));

  unmute_task(parent);
  assert(!task_is_muted(parent));
  assert(!task_is_muted(child));
  assert(!task_is_muted(grandchild));

  /* Child mute gates its subtree but not the parent. */
  mute_task(child);
  assert(!task_is_muted(parent));
  assert(task_is_muted(child));
  assert(task_is_muted(grandchild));

  unmute_task(child);
  assert(!task_is_muted(grandchild));
}

static void test_mute_gates_new_audio_only_except_cleanup(void) {
  reset_all();
  int userdata = 0;
  SchedulerTask *task = create_task(NULL, &userdata, NULL);
  assert(task != NULL);
  current_task = task;

  audio_instruction msg = {.type = NODE_SET_SCALAR, .tick = 0};
  push_msg(&ctx.msg_queue, msg);
  assert(atomic_load(&ctx.msg_queue.num_msgs) == 1);

  mute_task(task);

  const int blocked[] = {
      NODE_ADD,         NODE_ADD_BEFORE, NODE_SET_SCALAR, NODE_SET_BUFFER,
      NODE_SET_TRIG,    NODE_SET_INPUT,  NODE_PIPE_INPUT, NODE_MIX_INPUT,
  };
  for (size_t i = 0; i < sizeof(blocked) / sizeof(blocked[0]); i++) {
    push_msg(&ctx.msg_queue, (audio_instruction){.type = blocked[i]});
  }
  assert(atomic_load(&ctx.msg_queue.num_msgs) == 1);

  push_msg(&ctx.msg_queue, (audio_instruction){.type = NODE_REMOVE});
  cancel_audio_task(&ctx.msg_queue, task, 55);
  assert(atomic_load(&ctx.msg_queue.num_msgs) == 3);

  unmute_task(task);
  push_msg(&ctx.msg_queue, (audio_instruction){.type = NODE_SET_SCALAR});
  current_task = NULL;
  push_msg(&ctx.msg_queue, (audio_instruction){.type = NODE_SET_SCALAR});
  assert(atomic_load(&ctx.msg_queue.num_msgs) == 5);

  audio_instruction m = pop_msg(&ctx.msg_queue);
  assert(m.type == NODE_SET_SCALAR && m.task == task);

  m = pop_msg(&ctx.msg_queue);
  assert(m.type == NODE_REMOVE && m.task == task);

  m = pop_msg(&ctx.msg_queue);
  assert(m.type == AUDIO_CANCEL_TASK);
  assert(m.task == NULL);
  assert(m.payload.AUDIO_CANCEL_TASK.task == task);

  m = pop_msg(&ctx.msg_queue);
  assert(m.type == NODE_SET_SCALAR && m.task == task);

  m = pop_msg(&ctx.msg_queue);
  assert(m.type == NODE_SET_SCALAR && m.task == NULL);
  assert(atomic_load(&ctx.msg_queue.num_msgs) == 0);
}

static void test_mute_preserves_callback_timing(void) {
  reset_all();
  TaskProbe probe = {.max_steps = 3, .delay_seconds = 1.0, .emit_audio = 1};

  void *handle = ylc_play_pattern_start(0.0, reschedule_cb, &probe);
  assert(handle != NULL);
  mute_task(handle);

  process_at(0);
  assert(probe.steps == 1);
  assert(probe.ticks[0] == 0);
  assert(atomic_load(&ctx.msg_queue.num_msgs) == 0);

  const uint64_t lookahead = BUF_SIZE * SCHEDULER_LOOKAHEAD_SUBBLOCKS;
  process_at(48000 - lookahead);
  assert(probe.steps == 2);
  assert(probe.ticks[1] == 48000);
  assert(atomic_load(&ctx.msg_queue.num_msgs) == 0);

  unmute_task(handle);
  process_at(96000 - lookahead);
  assert(probe.steps == 3);
  assert(probe.ticks[2] == 96000);
  assert(probe.completed == 1);
  assert(atomic_load(&ctx.msg_queue.num_msgs) == 1);

  audio_instruction msg = pop_msg(&ctx.msg_queue);
  assert(msg.type == NODE_SET_SCALAR);
  assert(msg.task == handle);
}

/* ── Audio instruction queue guarantees ───────────────────── */

static void test_ring_fifo_wrap_capacity_and_drop(void) {
  reset_all();
  audio_instructions_queue *q = &ctx.msg_queue;

  for (int i = 0; i < MSG_QUEUE_MAX_SIZE; i++) {
    push_msg(q, (audio_instruction){.type = NODE_ADD, .tick = (uint64_t)i});
  }
  assert(atomic_load(&q->num_msgs) == MSG_QUEUE_MAX_SIZE);

  /* Full queue drops new messages instead of corrupting queued ones. */
  push_msg(q, (audio_instruction){.type = NODE_ADD, .tick = 9999});
  assert(atomic_load(&q->num_msgs) == MSG_QUEUE_MAX_SIZE);

  for (int i = 0; i < MSG_QUEUE_MAX_SIZE; i++) {
    assert(pop_msg(q).tick == (uint64_t)i);
  }
  assert(atomic_load(&q->num_msgs) == 0);

  for (int i = 0; i < MSG_QUEUE_MAX_SIZE; i++) {
    push_msg(q,
             (audio_instruction){.type = NODE_ADD, .tick = (uint64_t)(500 + i)});
  }
  for (int i = 0; i < MSG_QUEUE_MAX_SIZE; i++) {
    assert(pop_msg(q).tick == (uint64_t)(500 + i));
  }
  assert(atomic_load(&q->num_msgs) == 0);
}

static void test_push_msg_task_tagging(void) {
  reset_all();
  int a_ud = 0, b_ud = 0;
  SchedulerTask *a = create_task(NULL, &a_ud, NULL);
  SchedulerTask *b = create_task(NULL, &b_ud, NULL);
  assert(a != NULL && b != NULL);
  current_task = a;

  push_msg(&ctx.msg_queue, (audio_instruction){.type = NODE_SET_SCALAR, .tick = 1});
  push_msg(&ctx.msg_queue,
           (audio_instruction){.type = NODE_SET_TRIG, .tick = 2, .task = b});
  cancel_audio_task(&ctx.msg_queue, b, 33);
  current_task = NULL;
  push_msg(&ctx.msg_queue, (audio_instruction){.type = NODE_ADD, .tick = 3});
  assert(atomic_load(&ctx.msg_queue.num_msgs) == 4);

  audio_instruction m = pop_msg(&ctx.msg_queue);
  assert(m.task == (void *)a);

  m = pop_msg(&ctx.msg_queue);
  assert(m.task == (void *)b);

  m = pop_msg(&ctx.msg_queue);
  assert(m.type == AUDIO_CANCEL_TASK);
  assert(m.task == NULL);
  assert(m.payload.AUDIO_CANCEL_TASK.task == (void *)b);

  m = pop_msg(&ctx.msg_queue);
  assert(m.task == NULL);
}

static void test_audio_offset_shift_contract(void) {
  reset_all();
  assert(set_audio_offset(100) == 0);

  push_msg(&ctx.msg_queue, (audio_instruction){.type = NODE_SET_SCALAR, .tick = 50});
  assert(pop_msg(&ctx.msg_queue).tick == 150);

  void *task = (void *)(uintptr_t)0x1234;
  cancel_audio_task(&ctx.msg_queue, task, 50);
  audio_instruction cancel = pop_msg(&ctx.msg_queue);
  assert(cancel.type == AUDIO_CANCEL_TASK);
  assert(cancel.tick == 50);

  assert(set_audio_offset(-1) == -1);
  push_msg(&ctx.msg_queue, (audio_instruction){.type = NODE_SET_SCALAR, .tick = 10});
  assert(pop_msg(&ctx.msg_queue).tick == 110);

  assert(set_audio_offset(0) == 0);
  push_msg(&ctx.msg_queue, (audio_instruction){.type = NODE_SET_SCALAR, .tick = 10});
  assert(pop_msg(&ctx.msg_queue).tick == 10);

  assert(set_audio_offset(100) == 0);
  push_msg(&ctx.msg_queue,
           (audio_instruction){.type = NODE_SET_SCALAR, .tick = UINT64_MAX - 1});
  assert(pop_msg(&ctx.msg_queue).tick == UINT64_MAX);
  assert(set_audio_offset(0) == 0);
}

static void test_audio_events_offsets_boundaries_and_deferral(void) {
  reset_all();
  MockSynth *mock = create_mock_synth(4);
  audio_instruction msg;

  set_scalar_msg(&msg, &mock->node, 0, 0.1, 50, NULL);
  push_msg(&ctx.msg_queue, msg);
  set_scalar_msg(&msg, &mock->node, 1, 0.2, 100, NULL);
  push_msg(&ctx.msg_queue, msg);
  set_scalar_msg(&msg, &mock->node, 2, 0.3, 115, NULL);
  push_msg(&ctx.msg_queue, msg);
  set_scalar_msg(&msg, &mock->node, 3, 0.4, 116, NULL);
  push_msg(&ctx.msg_queue, msg);

  /* Block covers [100, 116): late fires at 0, end boundary deferred. */
  process_audio_events_pre(100, 16, &ctx.msg_queue);

  for (int i = 0; i < BUF_SIZE; i++) {
    assert(mock->inlet_bufs[0][i] == 0.1);
    assert(mock->inlet_bufs[1][i] == 0.2);
    assert(mock->inlet_bufs[3][i] == 0.0);
  }
  for (int i = 0; i < 15; i++) {
    assert(mock->inlet_bufs[2][i] == 0.0);
  }
  assert(mock->inlet_bufs[2][15] == 0.3);

  process_audio_events_post();
  process_audio_events_pre(116, 16, &ctx.msg_queue);
  for (int i = 0; i < BUF_SIZE; i++) {
    assert(mock->inlet_bufs[3][i] == 0.4);
  }
  process_audio_events_post();
  free(mock);
}

static void test_audio_events_same_tick_precedence(void) {
  reset_all();
  MockSynth *mock = create_mock_synth(1);
  audio_instruction first, second;

  set_scalar_msg(&first, &mock->node, 0, 0.25, 10, NULL);
  set_scalar_msg(&second, &mock->node, 0, 0.75, 10, NULL);
  push_msg(&ctx.msg_queue, first);
  push_msg(&ctx.msg_queue, second);

  process_audio_events_pre(0, BUF_SIZE, &ctx.msg_queue);

  /* Render view: earlier frames keep old value, later same-tick write wins. */
  for (int i = 0; i < 10; i++) {
    assert(mock->inlet_bufs[0][i] == 0.0);
  }
  for (int i = 10; i < BUF_SIZE; i++) {
    assert(mock->inlet_bufs[0][i] == 0.75);
  }
  process_audio_events_post();
  free(mock);
}

static void test_audio_events_cancel_scope_and_tick_order(void) {
  reset_all();
  MockSynth *mock = create_mock_synth(4);
  void *task_a = (void *)(uintptr_t)0xA1;
  void *task_b = (void *)(uintptr_t)0xB2;
  audio_instruction msg;

  set_scalar_msg(&msg, &mock->node, 0, 0.25, 10, task_a);
  push_msg(&ctx.msg_queue, msg);

  cancel_audio_task(&ctx.msg_queue, task_a, 15);
  set_scalar_msg(&msg, &mock->node, 1, 0.5, 15, task_a);
  push_msg(&ctx.msg_queue, msg);
  set_scalar_msg(&msg, &mock->node, 2, 0.75, 20, task_a);
  push_msg(&ctx.msg_queue, msg);
  set_scalar_msg(&msg, &mock->node, 3, 0.9, 20, task_b);
  push_msg(&ctx.msg_queue, msg);

  process_audio_events_pre(0, BUF_SIZE, &ctx.msg_queue);
  process_audio_events_post();

  for (int i = 0; i < BUF_SIZE; i++) {
    assert(mock->inlet_bufs[0][i] == 0.25);
    assert(mock->inlet_bufs[1][i] == 0.0);
    assert(mock->inlet_bufs[2][i] == 0.0);
    assert(mock->inlet_bufs[3][i] == 0.9);
  }
  free(mock);
}

static void test_audio_events_post_completes_single_message(void) {
  reset_all();
  MockSynth *mock = create_mock_synth(1);
  audio_instruction msg;

  set_scalar_msg(&msg, &mock->node, 0, 0.6, 37, NULL);
  push_msg(&ctx.msg_queue, msg);

  process_audio_events_pre(0, BUF_SIZE, &ctx.msg_queue);
  for (int i = 0; i < 37; i++) {
    assert(mock->inlet_bufs[0][i] == 0.0);
  }
  for (int i = 37; i < BUF_SIZE; i++) {
    assert(mock->inlet_bufs[0][i] == 0.6);
  }

  process_audio_events_post();
  for (int i = 0; i < BUF_SIZE; i++) {
    assert(mock->inlet_bufs[0][i] == 0.6);
  }
  free(mock);
}

static void test_audio_events_multi_write_post_state(void) {
  reset_all();
  MockSynth *mock = create_mock_synth(1);
  audio_instruction first, second;

  set_scalar_msg(&first, &mock->node, 0, 0.25, 10, NULL);
  set_scalar_msg(&second, &mock->node, 0, 0.75, 20, NULL);
  push_msg(&ctx.msg_queue, first);
  push_msg(&ctx.msg_queue, second);

  process_audio_events_pre(0, BUF_SIZE, &ctx.msg_queue);
  double *buf = mock->inlet_bufs[0];
  for (int i = 0; i < 10; i++) {
    assert(buf[i] == 0.0);
  }
  for (int i = 10; i < 20; i++) {
    assert(buf[i] == 0.25);
  }
  for (int i = 20; i < BUF_SIZE; i++) {
    assert(buf[i] == 0.75);
  }

  process_audio_events_post();
  for (int i = 0; i < BUF_SIZE; i++) {
    assert(buf[i] == 0.75);
  }
  free(mock);
}

static void test_audio_cancellations_beyond_256_tasks(void) {
  reset_all();
  MockSynth *mock = create_mock_synth(1);

  for (int batch = 0; batch < 300; batch += 100) {
    for (int i = 0; i < 100; i++) {
      void *task = (void *)(uintptr_t)(0x1000 + batch + i);
      cancel_audio_task(&ctx.msg_queue, task, 0);
    }
    process_audio_events_pre(0, 1, &ctx.msg_queue);
    process_audio_events_post();
  }

  audio_instruction msg;
  void *last_task = (void *)(uintptr_t)(0x1000 + 299);
  set_scalar_msg(&msg, &mock->node, 0, 0.8, 0, last_task);
  push_msg(&ctx.msg_queue, msg);
  process_audio_events_pre(0, 1, &ctx.msg_queue);
  process_audio_events_post();

  for (int i = 0; i < BUF_SIZE; i++) {
    assert(mock->inlet_bufs[0][i] == 0.0);
  }
  free(mock);
}

static void test_defer_quant_offset_alignment(void) {
  reset_all();
  atomic_store(&global_sample_position, 0);
  defer_quant_offset(1.0, 0.25, (DeferQuantCallback)log_cb);
  assert(scheduler_queue.events[0].tick == 12000);

  reset_all();
  atomic_store(&global_sample_position, 12000);
  defer_quant_offset(1.0, 0.25, (DeferQuantCallback)log_cb);
  assert(scheduler_queue.events[0].tick == 60000);

  reset_all();
  atomic_store(&global_sample_position, 13000);
  defer_quant_offset(1.0, 0.25, (DeferQuantCallback)log_cb);
  assert(scheduler_queue.events[0].tick == 60000);
}

/* ── Real scheduler thread guarantees ─────────────────────── */

static long monotonic_ms(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return ts.tv_sec * 1000L + ts.tv_nsec / 1000000L;
}

static void wait_for_count(atomic_int *count, int target, const char *what) {
  long deadline = monotonic_ms() + 3000;
  while (atomic_load(count) < target) {
    if (monotonic_ms() > deadline) {
      fprintf(stderr, "timeout waiting for %s\n", what);
      assert(0);
    }
    struct timespec pause = {0, 1000000};
    nanosleep(&pause, NULL);
  }
}

static atomic_int wake_count;
static uint64_t wake_tick;
static uint64_t wake_tl_tick;

static void wake_cb(void *userdata, uint64_t tick) {
  (void)userdata;
  wake_tick = tick;
  wake_tl_tick = get_tl_tick();
  atomic_fetch_add(&wake_count, 1);
}

static void test_thread_starts_once_and_wakes_on_push(void) {
  reset_all();
  atomic_store(&wake_count, 0);
  atomic_store(&global_sample_position, 1000);
  int marker = 0;

  assert(scheduler_event_loop() == 0);
  assert(scheduler_event_loop() == 0);
  assert(scheduler_thread_started);

  struct timespec pause = {0, 10000000};
  nanosleep(&pause, NULL);

  push_event(wake_cb, &marker, 0, 1000);
  wait_for_count(&wake_count, 1, "scheduler wake");

  assert(wake_tick == 1000);
  assert(wake_tl_tick == 1000);

  nanosleep(&pause, NULL);
  assert(atomic_load(&wake_count) == 1);
  assert(scheduler_queue.size == 0);
}

typedef struct {
  int id;
} FifoItem;

static atomic_int fifo_count;
static int fifo_order[8];

static void fifo_cb(void *userdata, uint64_t tick) {
  (void)tick;
  FifoItem *item = userdata;
  int idx = atomic_load(&fifo_count);
  if (idx < 8) {
    fifo_order[idx] = item->id;
  }
  atomic_store(&fifo_count, idx + 1);
}

static void test_thread_preserves_fifo_for_same_tick(void) {
  FifoItem items[5];
  atomic_store(&fifo_count, 0);

  struct timespec pause = {0, 5000000};
  nanosleep(&pause, NULL);

  for (int i = 0; i < 5; i++) {
    items[i].id = i;
    push_event(fifo_cb, &items[i], 0, 1000);
  }

  wait_for_count(&fifo_count, 5, "same-tick fifo");
  for (int i = 0; i < 5; i++) {
    assert(fifo_order[i] == i);
  }

  nanosleep(&pause, NULL);
  assert(atomic_load(&fifo_count) == 5);
}

static atomic_int cancel_entered;
static atomic_int cancel_release;
static atomic_int cancel_done;
static atomic_int cancel_steps;

static void blocking_step_cb(void *userdata, uint64_t tick) {
  (void)userdata;
  atomic_fetch_add(&cancel_steps, 1);
  atomic_store(&cancel_entered, 1);

  while (!atomic_load(&cancel_release)) {
    struct timespec pause = {0, 1000000};
    nanosleep(&pause, NULL);
  }

  /* Task is cancelled: this returns the handle but schedules nothing. */
  assert(ylc_schedule_current_task_event(tick, 0.0) != NULL);
  ylc_complete_current_task();
  atomic_store(&cancel_done, 1);
}

static void test_thread_cancel_suppresses_next_step(void) {
  atomic_store(&cancel_entered, 0);
  atomic_store(&cancel_release, 0);
  atomic_store(&cancel_done, 0);
  atomic_store(&cancel_steps, 0);
  atomic_store(&global_sample_position, 2000);

  int marker = 0;
  void *handle = ylc_play_pattern_start(0.0, blocking_step_cb, &marker);
  assert(handle != NULL);

  wait_for_count(&cancel_entered, 1, "blocking callback");
  cancel_task(handle);
  assert(atomic_load(&ctx.msg_queue.num_msgs) == 1);

  atomic_store(&cancel_release, 1);
  wait_for_count(&cancel_done, 1, "blocking callback exit");

  struct timespec pause = {0, 30000000};
  nanosleep(&pause, NULL);

  assert(atomic_load(&cancel_steps) == 1);
  pthread_mutex_lock(&scheduler_mutex);
  assert(scheduler_queue.size == 0);
  SchedulerTask *task = find_task(handle);
  assert(task != NULL && task->cancelled);
  pthread_mutex_unlock(&scheduler_mutex);

  audio_instruction cancel = pop_msg(&ctx.msg_queue);
  assert(cancel.type == AUDIO_CANCEL_TASK);
  assert(cancel.payload.AUDIO_CANCEL_TASK.task == handle);
  assert(atomic_load(&ctx.msg_queue.num_msgs) == 0);
}

/* ── Main ─────────────────────────────────────────────────── */

int main(void) {
  init_heap(&scheduler_queue);

  printf("\n=== Scheduler invariants: heap and dispatch ===\n");
  RUN_TEST(test_heap_fires_in_dispatch_then_fifo_order);
  RUN_TEST(test_event_fires_at_exact_tick_no_duplicates);
  RUN_TEST(test_callback_clock_is_logical_tick);
  RUN_TEST(test_callbacks_enqueue_same_wake_chain);
  RUN_TEST(test_delay_conversion_tracks_sample_rate);
  RUN_TEST(test_schedule_event_requires_userdata);
  RUN_TEST(test_defer_quant_aligns_to_next_boundary);
  RUN_TEST(test_defer_quant_offset_alignment);

  printf("\n=== Scheduler invariants: tasks ===\n");
  RUN_TEST(test_task_reschedule_ticks_and_completion);
  RUN_TEST(test_task_fractional_delays_no_drift);
  RUN_TEST(test_task_quant_start_alignment);
  RUN_TEST(test_task_lookahead_early_dispatch_keeps_tick);
  RUN_TEST(test_task_fork_inherits_logical_tick);
  RUN_TEST(test_cancel_is_recursive_idempotent_and_isolated);
  RUN_TEST(test_invalid_or_completed_operations_noops);

  printf("\n=== Scheduler invariants: mute ===\n");
  RUN_TEST(test_mute_inheritance_chain_and_restore);
  RUN_TEST(test_mute_gates_new_audio_only_except_cleanup);
  RUN_TEST(test_mute_preserves_callback_timing);

  printf("\n=== Scheduler invariants: audio instructions ===\n");
  RUN_TEST(test_ring_fifo_wrap_capacity_and_drop);
  RUN_TEST(test_push_msg_task_tagging);
  RUN_TEST(test_audio_offset_shift_contract);
  RUN_TEST(test_audio_events_offsets_boundaries_and_deferral);
  RUN_TEST(test_audio_events_same_tick_precedence);
  RUN_TEST(test_audio_events_cancel_scope_and_tick_order);
  RUN_TEST(test_audio_events_post_completes_single_message);
  RUN_TEST(test_audio_events_multi_write_post_state);
  RUN_TEST(test_audio_cancellations_beyond_256_tasks);

  printf("\n=== Scheduler invariants: real thread ===\n");
  RUN_TEST(test_thread_starts_once_and_wakes_on_push);
  RUN_TEST(test_thread_preserves_fifo_for_same_tick);
  RUN_TEST(test_thread_cancel_suppresses_next_step);

  printf("\n%d/%d tests passed.\n\n", tests_passed, tests_run);
  return tests_passed == tests_run ? 0 : 1;
}
