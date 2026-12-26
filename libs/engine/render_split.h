#ifndef _ENGINE_RENDER_SPLIT_H
#define _ENGINE_RENDER_SPLIT_H

#include "ctx.h"

// shortcut: linear lookup per edge, use an index if rebuild profiling warrants it.
static inline int render_plan_index(const AudioRenderPlan *plan,
                                    const Node *node) {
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
