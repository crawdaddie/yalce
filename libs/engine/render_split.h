#ifndef _ENGINE_RENDER_SPLIT_H
#define _ENGINE_RENDER_SPLIT_H

#include "ctx.h"

static inline uintptr_t render_node_hash(const Node *node) {
  uintptr_t key = (uintptr_t)node;
  return (key >> 4) ^ (key >> 13);
}

// Two slots per op keep linear probing below half full. Zero means empty.
static inline int *render_plan_slot(const AudioRenderPlan *plan,
                                    const Node *node) {
  size_t mask = (size_t)INDEX_SLOTS_PER_OP * plan->capacity - 1;
  size_t slot = render_node_hash(node) & mask;
  while (plan->index[slot] && plan->ops[plan->index[slot] - 1].node != node) {
    slot = (slot + 1) & mask;
  }
  return &plan->index[slot];
}

static inline int render_plan_index(const AudioRenderPlan *plan,
                                    const Node *node) {
  if (plan->index) {
    return *render_plan_slot(plan, node) - 1;
  }
  // Allocation failure keeps the serial lookup usable.
  for (int i = 0; i < plan->len; i++) {
    if (plan->ops[i].node == node) {
      return i;
    }
  }
  return -1;
}

typedef enum { RENDER_STAGES, RENDER_DEPENDENCIES } RenderSplitMode;

void render_split_build(AudioRenderPlan *plan, RenderSplitMode mode);
void render_plan_free(AudioRenderPlan *plan);

#endif
