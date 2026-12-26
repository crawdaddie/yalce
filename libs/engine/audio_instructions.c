#include "./audio_instructions.h"
#include "ctx.h"
#include "scheduling.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define AUDIO_EVENT_HEAP_MAX MSG_QUEUE_MAX_SIZE

typedef struct {
  audio_instruction msg;
  uint64_t sequence;
} AudioPending;

static AudioPending event_heap[AUDIO_EVENT_HEAP_MAX];
static int event_heap_size;
static AudioPending active_events[AUDIO_EVENT_HEAP_MAX];
static int active_offsets[AUDIO_EVENT_HEAP_MAX];
static int active_event_count;
static uint64_t event_sequence;

typedef struct {
  void *task;
  uint64_t tick;
} AudioCancellation;

static AudioCancellation *cancellations = NULL;
static size_t cancellation_cap = 0;
static size_t cancellation_count = 0;
static bool cancellation_dirty = false;
static atomic_int audio_offset;

int set_audio_offset(int samples) {
  if (samples < 0) {
    return -1;
  }
  atomic_store_explicit(&audio_offset, samples, memory_order_relaxed);
  return 0;
}

uint64_t audio_event_tick(uint64_t tick) {
  uint64_t offset = atomic_load_explicit(&audio_offset, memory_order_relaxed);
  return offset > UINT64_MAX - tick ? UINT64_MAX : tick + offset;
}

static int audio_event_before(AudioPending left, AudioPending right) {
  if (left.msg.tick != right.msg.tick) {
    return left.msg.tick < right.msg.tick;
  }
  return left.sequence < right.sequence;
}

static void swap_events(AudioPending *left, AudioPending *right) {
  AudioPending tmp = *left;
  *left = *right;
  *right = tmp;
}

static void heap_up(int index) {
  while (index > 0) {
    int parent = (index - 1) / 2;
    if (!audio_event_before(event_heap[index], event_heap[parent])) {
      return;
    }
    swap_events(&event_heap[index], &event_heap[parent]);
    index = parent;
  }
}

static void heap_down(int index) {
  for (;;) {
    int left = index * 2 + 1;
    int right = left + 1;
    int smallest = index;

    if (left < event_heap_size &&
        audio_event_before(event_heap[left], event_heap[smallest])) {
      smallest = left;
    }
    if (right < event_heap_size &&
        audio_event_before(event_heap[right], event_heap[smallest])) {
      smallest = right;
    }
    if (smallest == index) {
      return;
    }
    swap_events(&event_heap[index], &event_heap[smallest]);
    index = smallest;
  }
}

static int heap_push(audio_instruction msg) {
  if (event_heap_size >= AUDIO_EVENT_HEAP_MAX) {
    return 0;
  }

  event_heap[event_heap_size] =
      (AudioPending){.msg = msg, .sequence = event_sequence++};
  heap_up(event_heap_size++);
  return 1;
}

static AudioPending heap_pop(void) {
  AudioPending result = event_heap[0];
  event_heap[0] = event_heap[--event_heap_size];
  if (event_heap_size > 0) {
    heap_down(0);
  }
  return result;
}

static size_t cancellation_hash(const void *ptr) {
  uintptr_t value = (uintptr_t)ptr;
  value ^= value >> 16;
  value *= (uintptr_t)0x7feb352dU;
  value ^= value >> 15;
  return (size_t)value;
}

static void cancellation_rehash(size_t next_cap) {
  AudioCancellation *next = calloc(next_cap, sizeof(*next));
  if (!next) {
    return;
  }
  size_t mask = next_cap - 1;
  for (size_t i = 0; i < cancellation_cap; ++i) {
    if (!cancellations[i].task) {
      continue;
    }
    size_t pos = cancellation_hash(cancellations[i].task) & mask;
    while (next[pos].task) {
      pos = (pos + 1) & mask;
    }
    next[pos] = cancellations[i];
  }
  free(cancellations);
  cancellations = next;
  cancellation_cap = next_cap;
}

static int event_cancelled(audio_instruction msg) {
  if (!msg.task || cancellation_count == 0) {
    return 0;
  }

  size_t mask = cancellation_cap - 1;
  size_t pos = cancellation_hash(msg.task) & mask;
  for (;;) {
    AudioCancellation *entry = &cancellations[pos];
    if (!entry->task) {
      return 0;
    }
    if (entry->task == msg.task) {
      return msg.tick >= entry->tick;
    }
    pos = (pos + 1) & mask;
  }
}

static void record_cancellation(audio_instruction msg) {
  void *task = msg.payload.AUDIO_CANCEL_TASK.task;
  if (!task) {
    return;
  }

  if (cancellation_count == 0 && cancellation_dirty && cancellations) {
    memset(cancellations, 0, cancellation_cap * sizeof(*cancellations));
    cancellation_dirty = false;
  }
  if (cancellation_cap == 0 ||
      (cancellation_count + 1) * 2 > cancellation_cap) {
    cancellation_rehash(cancellation_cap ? cancellation_cap * 2 : 64);
  }
  if (!cancellations) {
    return;
  }

  size_t mask = cancellation_cap - 1;
  size_t pos = cancellation_hash(task) & mask;
  for (;;) {
    AudioCancellation *entry = &cancellations[pos];
    if (!entry->task) {
      entry->task = task;
      entry->tick = msg.tick;
      cancellation_count++;
      cancellation_dirty = true;
      return;
    }
    if (entry->task == task) {
      if (msg.tick < entry->tick) {
        entry->tick = msg.tick;
      }
      return;
    }
    pos = (pos + 1) & mask;
  }
}

void node_connect_input(int idx, NodeRef node, NodeRef input);

static Node *jit_inlet_node(Node *node, int input) {
  if (!node || input < 0 || input >= MAX_INPUTS) {
    return NULL;
  }
  return (Node *)node->connections[input].source_node_index;
}

static inline int node_pending_free(Node *node) {
  return !node || node->trig_end;
}

static void process_msg_pre(int frame_offset, audio_instruction msg) {

  switch (msg.type) {
  case NODE_ADD: {
    struct NODE_ADD payload = msg.payload.NODE_ADD;
    if (node_pending_free(payload.target)) {
      break;
    }
    payload.target->frame_offset = frame_offset;
    audio_ctx_add(payload.target);

    break;
  }

  case NODE_ADD_BEFORE: {
    struct NODE_ADD_BEFORE payload = msg.payload.NODE_ADD_BEFORE;
    if (node_pending_free(payload.node) || node_pending_free(payload.target)) {
      break;
    }
    payload.node->frame_offset = frame_offset;
    audio_ctx_add_before(payload.target, payload.node);
    break;
  }

  case NODE_SET_SCALAR: {
    struct NODE_SET_SCALAR payload = msg.payload.NODE_SET_SCALAR;
    Node *node = payload.target;
    if (node_pending_free(node)) {
      break;
    }

    Node *inlet_node = jit_inlet_node(node, payload.input);
    if (inlet_node && inlet_node->output.buf) {
      for (int i = frame_offset; i < BUF_SIZE; i++) {
        inlet_node->output.buf[i] = payload.value;
      }
    }

    break;
  }

  case NODE_SET_BUFFER: {
    struct NODE_SET_BUFFER payload = msg.payload.NODE_SET_BUFFER;
    if (node_pending_free(payload.target)) {
      break;
    }

    void **slot = node_buf_slot(payload.target, payload.param);
    if (slot) {
      *slot = payload.value;
    }
    break;
  }

  case NODE_SET_INPUT: {
    struct NODE_SET_INPUT payload = msg.payload.NODE_SET_INPUT;
    Node *node = payload.target;
    Node *buf = payload.value;
    if (node_pending_free(node) || (buf && buf->trig_end)) {
      break;
    }

    if (payload.input >= 0 && payload.input < MAX_INPUTS) {
      node_connect_input(payload.input, node, buf);
      audio_ctx_mark_dirty();
    }

    break;
  }

  case NODE_PIPE_INPUT: {
    struct NODE_PIPE_INPUT payload = msg.payload.NODE_PIPE_INPUT;
    Node *node = payload.target;
    Node *buf = payload.value;
    if (node_pending_free(node) || node_pending_free(buf)) {
      break;
    }

    if (payload.input >= 0 && payload.input < MAX_INPUTS) {
      buf->frame_offset = frame_offset;
      buf->write_to_output = false;
      node_connect_input(payload.input, node, buf);
      audio_ctx_mark_dirty();
    }

    break;
  }

  case NODE_REPLACE: {
    struct NODE_REPLACE payload = msg.payload.NODE_REPLACE;
    if (payload.target && payload.source) {
      node_swap_dsp(payload.target, payload.source);
      audio_ctx_mark_dirty();
    }
    break;
  }

  case NODE_MIX_INPUT: {
    struct NODE_MIX_INPUT payload = msg.payload.NODE_MIX_INPUT;
    Node *mixer = payload.mixer;
    Node *source = payload.source;
    if (node_pending_free(payload.target) || node_pending_free(mixer) ||
        node_pending_free(source) || source == payload.target ||
        payload.input < 0 || payload.input >= MAX_INPUTS) {
      break;
    }

    // A reconnected bus starts empty after an intervening input change.
    if (jit_inlet_node(payload.target, payload.input) != mixer) {
      mixer->mix_head = NULL;
      node_connect_input(payload.input, payload.target, mixer);
    }

    // A second insertion would make the intrusive source list cyclic.
    for (Node *it = mixer->mix_head; it; it = it->mix_next) {
      if (it == source) {
        return;
      }
    }
    source->frame_offset = frame_offset;
    source->write_to_output = false;
    source->mix_next = mixer->mix_head;
    mixer->mix_head = source;
    audio_ctx_mark_dirty();

    break;
  }

  case NODE_SET_TRIG: {
    struct NODE_SET_TRIG payload = msg.payload.NODE_SET_TRIG;
    Node *node = payload.target;
    if (node_pending_free(node)) {
      break;
    }

    Node *inlet_node = jit_inlet_node(node, payload.input);
    if (inlet_node && inlet_node->output.buf) {
      inlet_node->output.buf[frame_offset] = 1.0;
    }

    break;
  }
  case NODE_REMOVE: {
    struct NODE_REMOVE payload = msg.payload.NODE_REMOVE;
    if (payload.target) {
      payload.target->trig_end = true;
      audio_ctx_mark_dirty();
    }
    break;
  }
  default:
    break;
  }
}

static void process_msg_post(int frame_offset, audio_instruction msg) {
  switch (msg.type) {
  case NODE_ADD: {
    break;
  }

  case NODE_SET_SCALAR: {

    struct NODE_SET_SCALAR payload = msg.payload.NODE_SET_SCALAR;
    Node *node = payload.target;
    if (node_pending_free(node)) {
      break;
    }

    Node *inlet_node = jit_inlet_node(node, payload.input);
    if (inlet_node) {
      for (int i = 0; i < frame_offset; i++) {
        inlet_node->output.buf[i] = payload.value;
      }
    }

    break;
  }

  case NODE_SET_TRIG: {
    struct NODE_SET_TRIG payload = msg.payload.NODE_SET_TRIG;
    Node *node = payload.target;
    if (node_pending_free(node)) {
      break;
    }

    Node *inlet_node = jit_inlet_node(node, payload.input);
    if (inlet_node && inlet_node->output.buf) {
      inlet_node->output.buf[frame_offset] = 0.0;
    }
    break;
  }
  default:
    break;
  }
}

static void apply_scalar_run(int start, int end) {
  audio_instruction *first = &active_events[start].msg;
  Node *node = first->payload.NODE_SET_SCALAR.target;
  if (node_pending_free(node)) {
    return;
  }

  Node *inlet_node = jit_inlet_node(node, first->payload.NODE_SET_SCALAR.input);
  if (!inlet_node || !inlet_node->output.buf) {
    return;
  }

  double *buf = inlet_node->output.buf;
  for (int k = start; k < end; ++k) {
    int offset = active_offsets[k];
    int limit = (k + 1 < end) ? active_offsets[k + 1] : BUF_SIZE;
    double value = active_events[k].msg.payload.NODE_SET_SCALAR.value;
    for (int i = offset; i < limit; ++i) {
      buf[i] = value;
    }
  }
}

void process_audio_events_pre(uint64_t current_tick, int frame_count,
                              audio_instructions_queue *queue) {
  active_event_count = 0;

  // Drain the single-writer ring in batches; one atomic update per block.
  int read = atomic_load_explicit(&queue->read_ptr, memory_order_relaxed);
  for (;;) {
    int write = atomic_load_explicit(&queue->write_ptr, memory_order_acquire);
    int drained = 0;
    int failed = 0;
    while (read != write) {
      audio_instruction msg = queue->buffer[read];
      read = (read + 1) % MSG_QUEUE_MAX_SIZE;
      drained++;
      if (!heap_push(msg)) {
        fprintf(stderr, "Audio event heap full\n");
        failed = 1;
        break;
      }
    }
    if (drained > 0) {
      atomic_store_explicit(&queue->read_ptr, read, memory_order_release);
      atomic_fetch_sub_explicit(&queue->num_msgs, drained,
                                memory_order_release);
    }
    if (failed) {
      break;
    }
    if (atomic_load_explicit(&queue->write_ptr, memory_order_acquire) ==
        read) {
      break;
    }
  }

  uint64_t end_tick = current_tick + (uint64_t)frame_count;
  while (event_heap_size > 0 && event_heap[0].msg.tick < end_tick) {
    AudioPending event = heap_pop();

    if (event.msg.type == AUDIO_CANCEL_TASK) {
      record_cancellation(event.msg);
      continue;
    }

    if (event_cancelled(event.msg)) {
      continue;
    }

    int offset = event.msg.tick < current_tick
                     ? 0
                     : (int)(event.msg.tick - current_tick);
    if (active_event_count < AUDIO_EVENT_HEAP_MAX) {
      active_events[active_event_count] = event;
      active_offsets[active_event_count] = offset;
      active_event_count++;
    }
  }

  // Apply scalar writes in contiguous same-sink runs as disjoint segments.
  for (int i = 0; i < active_event_count;) {
    audio_instruction *msg = &active_events[i].msg;
    if (msg->type == NODE_SET_SCALAR) {
      int j = i + 1;
      while (j < active_event_count &&
             active_events[j].msg.type == NODE_SET_SCALAR &&
             active_events[j].msg.payload.NODE_SET_SCALAR.target ==
                 msg->payload.NODE_SET_SCALAR.target &&
             active_events[j].msg.payload.NODE_SET_SCALAR.input ==
                 msg->payload.NODE_SET_SCALAR.input) {
        j++;
      }
      apply_scalar_run(i, j);
      i = j;
    } else {
      process_msg_pre(active_offsets[i], *msg);
      i++;
    }
  }
}

void process_audio_events_post(void) {
  // Forward order: later events overwrite earlier values in overlapping heads.
  for (int i = 0; i < active_event_count;) {
    audio_instruction *msg = &active_events[i].msg;
    if (msg->type == NODE_SET_SCALAR) {
      int j = i + 1;
      while (j < active_event_count &&
             active_events[j].msg.type == NODE_SET_SCALAR &&
             active_events[j].msg.payload.NODE_SET_SCALAR.target ==
                 msg->payload.NODE_SET_SCALAR.target &&
             active_events[j].msg.payload.NODE_SET_SCALAR.input ==
                 msg->payload.NODE_SET_SCALAR.input) {
        j++;
      }
      process_msg_post(active_offsets[j - 1], active_events[j - 1].msg);
      i = j;
    } else {
      process_msg_post(active_offsets[i], *msg);
      i++;
    }
  }
  active_event_count = 0;
}
void print_msg(audio_instruction *msg) {
  printf("[%lu]", (unsigned long)msg->tick);
  switch (msg->type) {
  case NODE_ADD: {
    printf(" node_add %p", msg->payload.NODE_ADD.target);
    break;
  }
  case NODE_ADD_BEFORE: {
    printf(" node_add_before %p <- %p", msg->payload.NODE_ADD_BEFORE.target,
           msg->payload.NODE_ADD_BEFORE.node);
    break;
  }
  case NODE_SET_SCALAR: {

    printf(" node_set_scalar %p[%d] %f\n", msg->payload.NODE_SET_SCALAR.target,
           msg->payload.NODE_SET_SCALAR.input,
           msg->payload.NODE_SET_SCALAR.value);
    break;
    // case NODE_REMOVE,
    // case NODE_SET_INPUT,
  }
  case NODE_SET_TRIG: {

    printf(" node_set_trig ");
    break;
  }
  case NODE_SET_BUFFER: {
    printf(" node_set_buffer %p[%d] <- %p\n",
           msg->payload.NODE_SET_BUFFER.target,
           msg->payload.NODE_SET_BUFFER.param,
           msg->payload.NODE_SET_BUFFER.value);
    break;
  }
  case NODE_SET_INPUT: {
    printf(" node_set_input %p[%d] <- %p\n",
           msg->payload.NODE_SET_INPUT.target, msg->payload.NODE_SET_INPUT.input,
           msg->payload.NODE_SET_INPUT.value);
    break;
  }
  case NODE_PIPE_INPUT: {
    printf(" node_pipe_input %p[%d] <- %p\n",
           msg->payload.NODE_PIPE_INPUT.target,
           msg->payload.NODE_PIPE_INPUT.input,
           msg->payload.NODE_PIPE_INPUT.value);
    break;
  }
  case NODE_MIX_INPUT: {
    printf(" node_mix_input %p <- %p\n", msg->payload.NODE_MIX_INPUT.mixer,
           msg->payload.NODE_MIX_INPUT.source);
    break;
  }
  case NODE_REPLACE:
    printf(" node_replace %p <- %p", msg->payload.NODE_REPLACE.target,
           msg->payload.NODE_REPLACE.source);
    break;
  case NODE_REMOVE: {
    printf(" node_remove %p\n", msg->payload.NODE_REMOVE.target);
    break;
  }
  }
}

void push_msg(audio_instructions_queue *queue, audio_instruction msg) {
  if (msg.type != AUDIO_CANCEL_TASK && !msg.task) {
    msg.task = get_current_task_token();
  }

  // Suppress new actions while leaving cleanup and pattern timing intact.
  // shortcut: queued actions survive mute; gate dispatch for immediate mutes.
  if (msg.type != AUDIO_CANCEL_TASK && msg.type != NODE_REMOVE &&
      task_is_muted(msg.task)) {
    return;
  }

  if (atomic_load_explicit(&queue->num_msgs, memory_order_relaxed) ==
      MSG_QUEUE_MAX_SIZE) {
    fprintf(stderr, "Audio Instruction Error: Command FIFO full\n");
    return;
  }

  // Shift audio deadlines once; cancellation must still stop pending events.
  if (msg.type != AUDIO_CANCEL_TASK) {
    msg.tick = audio_event_tick(msg.tick);
  }

  int write_ptr = atomic_load_explicit(&queue->write_ptr, memory_order_relaxed);
  *(queue->buffer + write_ptr) = msg;
  atomic_store_explicit(&queue->write_ptr,
                        (write_ptr + 1) % MSG_QUEUE_MAX_SIZE,
                        memory_order_release);
  atomic_fetch_add_explicit(&queue->num_msgs, 1, memory_order_release);
}

void cancel_audio_task(audio_instructions_queue *queue, void *task,
                       uint64_t tick) {
  if (!queue || !task) {
    return;
  }

  push_msg(queue, (audio_instruction){
                         .type = AUDIO_CANCEL_TASK,
                         .tick = tick,
                         .payload.AUDIO_CANCEL_TASK = {.task = task}});
}

audio_instruction pop_msg(audio_instructions_queue *queue) {
  int read_ptr = atomic_load_explicit(&queue->read_ptr, memory_order_relaxed);
  audio_instruction msg = *(queue->buffer + read_ptr);
  atomic_store_explicit(&queue->read_ptr,
                        (read_ptr + 1) % MSG_QUEUE_MAX_SIZE,
                        memory_order_release);
  atomic_fetch_sub_explicit(&queue->num_msgs, 1, memory_order_release);
  return msg;
}

audio_instruction *create_bundle(int length) {
  return malloc(sizeof(audio_instruction) * length);
}

// Audio-thread-local deferral buffer — only touched by the audio thread,
// no synchronization needed. Replaces the old cross-thread overflow_queue.
#define DEFERRED_MAX 64
static audio_instruction deferred_msgs[DEFERRED_MAX];
static int num_deferred = 0;

int process_msg_queue_pre(uint64_t current_tick, int frame_count,
                          audio_instructions_queue *queue) {

  // Process deferred messages that are now due
  int still_deferred = 0;
  for (int i = 0; i < num_deferred; i++) {
    audio_instruction *m = &deferred_msgs[i];
    if (m->tick < current_tick) {
      process_msg_pre(0, *m);
    } else if (m->tick - current_tick < frame_count) {
      process_msg_pre(m->tick - current_tick, *m);
    } else {
      deferred_msgs[still_deferred++] = *m;
    }
  }
  num_deferred = still_deferred;

  // Drain the ring buffer
  int read_ptr = atomic_load_explicit(&queue->read_ptr, memory_order_relaxed);
  int write_ptr = atomic_load_explicit(&queue->write_ptr, memory_order_acquire);
  audio_instruction *msg;
  int consumed = 0;
  while (read_ptr != write_ptr) {
    msg = queue->buffer + read_ptr;

    if (msg->tick < current_tick) {
      process_msg_pre(0, *msg);
    } else if (msg->tick - current_tick >= frame_count) {
      // too early — defer locally
      if (num_deferred < DEFERRED_MAX) {
        deferred_msgs[num_deferred++] = *msg;
      }
    } else {
      process_msg_pre(msg->tick - current_tick, *msg);
    }

    read_ptr = (read_ptr + 1) % MSG_QUEUE_MAX_SIZE;
    consumed++;
  }

  return consumed;
}

void process_msg_queue_post(uint64_t current_tick, int frame_count,
                            audio_instructions_queue *queue, int consumed) {
  audio_instruction msg;
  while (consumed--) {
    msg = pop_msg(queue);
    if (msg.tick < current_tick) {
      process_msg_post(0, msg);
    } else if (msg.tick - current_tick >= frame_count) {
      // was deferred, skip post-processing
    } else {
      int frame_offset = msg.tick - current_tick;
      process_msg_post(frame_offset, msg);
    }
  }
}
