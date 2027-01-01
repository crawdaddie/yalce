#ifndef _ENGINE_AUDIO_INSTRUCTIONS_QUEUE_H
#define _ENGINE_AUDIO_INSTRUCTIONS_QUEUE_H
#include "node.h"
#include <stdatomic.h>
#include <stdint.h>
typedef struct {
  enum {
    NODE_ADD,
    NODE_ADD_BEFORE,
    NODE_SET_SCALAR,
    NODE_SET_BUFFER,
    NODE_SET_TRIG,
    NODE_REMOVE,
    NODE_SET_INPUT,
    NODE_PIPE_INPUT,
    NODE_MIX_INPUT,
    AUDIO_CANCEL_TASK,
    NODE_REPLACE,
  } type;
  // int frame_offset;
  uint64_t tick;

  union {
    struct NODE_ADD {
      Node *target;
      Node *group;
    } NODE_ADD;

    struct NODE_ADD_BEFORE {
      Node *target;
      Node *node;
    } NODE_ADD_BEFORE;

    struct NODE_SET_SCALAR {
      Node *target;
      int input;
      double value;
    } NODE_SET_SCALAR;

    struct NODE_SET_BUFFER {
      Node *target;
      int param;
      void *value;
    } NODE_SET_BUFFER;

    struct NODE_SET_INPUT {
      Node *target;
      int input;
      Node *value;
    } NODE_SET_INPUT;

    struct NODE_PIPE_INPUT {
      Node *target;
      int input;
      Node *value;
    } NODE_PIPE_INPUT;

    struct NODE_MIX_INPUT {
      Node *target;
      int input;
      Node *mixer;
      Node *source;
    } NODE_MIX_INPUT;

    struct NODE_SET_TRIG {
      Node *target;
      int input;
    } NODE_SET_TRIG;

    struct NODE_REPLACE {
      Node *target;
      Node *source;
    } NODE_REPLACE;

    struct NODE_REMOVE {
      Node *target;
    } NODE_REMOVE;

    struct AUDIO_CANCEL_TASK {
      void *task;
    } AUDIO_CANCEL_TASK;

  } payload;
  void *task;
} audio_instruction;

#define MSG_QUEUE_MAX_SIZE 256
// Single-reader single-writer lock-free FIFO queue.
// Scheduler thread = sole writer, audio thread = sole reader.
typedef struct {
  audio_instruction buffer[MSG_QUEUE_MAX_SIZE];
  atomic_int read_ptr;
  atomic_int write_ptr;
  atomic_int num_msgs;
} audio_instructions_queue;

void push_msg(audio_instructions_queue *queue, audio_instruction msg);
// Delay future audio messages in samples; negative values return -1 unchanged.
int set_audio_offset(int samples);
uint64_t audio_event_tick(uint64_t tick);
audio_instruction pop_msg(audio_instructions_queue *queue);
void cancel_audio_task(audio_instructions_queue *queue, void *task,
                       uint64_t tick);
audio_instruction *create_bundle(int length);
void print_msg(audio_instruction *msg);

int process_msg_queue_pre(uint64_t current_tick, int frame_count,
                          audio_instructions_queue *queue);

void process_msg_queue_post(uint64_t current_tick, int frame_count,
                            audio_instructions_queue *queue, int consumed);

void process_audio_events_pre(uint64_t current_tick, int frame_count,
                              audio_instructions_queue *queue);
void process_audio_events_post(void);
#endif
