#ifndef _ENGINE_NODE_H
#define _ENGINE_NODE_H

#include "common.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef void (*frame_perform_func_t)(void *ptr, void *state, void *inputs,
                                     int frame, double spf);
typedef void (*block_perform_func_t)(void *node, void *state, void *inputs,
                                     int begin, int end, double spf);
typedef void (*node_state_init_func_t)(void *state);

// Buffer / Signal information
typedef struct {
  int layout;  // Number of channels in the buffer
  int size;    // Buffer capacity in frames
  double *buf; // Pointer to actual buffer data
} Signal;

typedef struct {
  uint64_t
      source_node_index; // Index of source node in graph - can be a raw pointer
  int input_index;       // Which input slot this connects to
} Connection;

typedef struct Node {
  frame_perform_func_t frame_perform;
  int frame_offset;
  int num_inputs;                     // Number of inputs this node has
  Connection connections[MAX_INPUTS]; // Input connections
  Signal output;                      // Output buffer
  int state_size;                     // Size of node-specific state
  uint64_t buffer_param_mask;
  int buffer_offsets[MAX_INPUTS];
  int write_to_output;
  bool trig_end;
  bool worker_safe;
  bool published; // Producer-owned. Submitted nodes only change between blocks.
  struct Node *next; // For execution ordering
  char *meta;
  void *state_ptr;
  node_state_init_func_t state_init;
  struct Node *bus;
  struct Node *alloc_next; // For host-owned allocation tracking (ylc_clap)
  struct Node *mix_head;  // Mix bus: head of summed source nodes (this node is
                          // a mix bus when non-NULL)
  struct Node *mix_next;  // Mix bus: link to the next source in the bus's list
  block_perform_func_t block_perform; // Optional, renders [begin, end).
  struct Node **mix_buses; // Producer-owned buses awaiting or reusing an input.
} Node;

typedef Node *NodeRef;
typedef Signal *SignalRef;
typedef Node *Synth;

// Keep routing and ownership on the destination when swapping DSP code.
static inline void node_swap_dsp(Node *target, Node *source) {
  target->frame_perform = source->frame_perform;
  target->block_perform = source->block_perform;
  // The producer reads these dimensions while preparing future mix buses.
  __atomic_store_n(&target->num_inputs, source->num_inputs, __ATOMIC_RELAXED);
  for (int i = 0; i < MAX_INPUTS; i++) {
    target->connections[i] = source->connections[i];
    target->buffer_offsets[i] = source->buffer_offsets[i];
  }
  target->output.buf = source->output.buf;
  target->output.size = source->output.size;
  __atomic_store_n(&target->output.layout, source->output.layout, __ATOMIC_RELAXED);
  target->state_size = source->state_size;
  target->buffer_param_mask = source->buffer_param_mask;
  target->trig_end = source->trig_end;
  // Both handles can still render against the same state and output.
  target->worker_safe = false;
  source->worker_safe = false;
  target->meta = source->meta;
  target->state_ptr = source->state_ptr;
  target->state_init = source->state_init;
}

static inline void *node_state(Node *node) {
  if (!node) {
    return NULL;
  }
  return node->state_ptr ? node->state_ptr : (void *)(node + 1);
}

static inline double node_read_lane(const Node *node, int frame, int lane) {
  if (!node || !node->output.buf || frame < 0 || frame >= node->output.size ||
      lane < 0) {
    return 0.0;
  }

  int layout = node->output.layout > 0 ? node->output.layout : 1;
  int source_lane = lane < layout ? lane : 0;
  return node->output.buf[(size_t)frame * (size_t)layout + source_lane];
}

static inline void **node_buf_slot(NodeRef node, int param) {
  if (!node || !node->state_ptr || param < 0 || param >= MAX_INPUTS ||
      !(node->buffer_param_mask & (UINT64_C(1) << param))) {
    return NULL;
  }

  int offset = node->buffer_offsets[param];
  if (offset < 0 || offset + (int)sizeof(void *) > node->state_size) {
    return NULL;
  }

  return (void **)((char *)node->state_ptr + offset);
}

/* Pluggable node allocator. A host (e.g. ylc_clap) can install its own
   allocator to own node memory/lifetimes instead of using the default
   calloc/free. When the installed allocator is NULL, node creation falls
   back to calloc/free so the standalone engine/audio_jit path is
   unchanged. */
typedef struct ylc_node_allocator {
  void *(*alloc)(size_t size, void *user_data);
  void (*free)(void *ptr, void *user_data);
  void *user_data;
} ylc_node_allocator_t;

const ylc_node_allocator_t *ylc_node_allocator_get(void);
void ylc_node_allocator_set(const ylc_node_allocator_t *allocator);

#endif
