#include "render_split.h"
#include <stdlib.h>

static bool add_worker_edge(AudioRenderPlan *plan, int source, int target) {
  if (plan->worker_edge_count == plan->worker_edge_capacity) {
    size_t capacity = plan->worker_edge_capacity ? plan->worker_edge_capacity * 2 : 16;
    if (capacity > SIZE_MAX / sizeof(*plan->worker_edges)) {
      return false;
    }
    AudioRenderEdge *edges = realloc(plan->worker_edges, capacity * sizeof(*edges));
    if (!edges) {
      return false;
    }
    plan->worker_edges = edges;
    plan->worker_edge_capacity = capacity;
  }

  size_t edge = plan->worker_edge_count++;
  plan->worker_edges[edge] = (AudioRenderEdge){target, plan->ops[source].worker_edge};
  plan->ops[source].worker_edge = edge;
  plan->ops[target].worker_deps++;
  return true;
}

static bool add_dependency(AudioRenderPlan *plan, int target, int region,
                            const Node *source, int *stage) {
  int index = render_plan_index(plan, source);
  if (index < 0 || index >= target) {
    return true;
  }
  if (plan->ops[index].dsp_stage >= *stage) {
    *stage = plan->ops[index].dsp_stage + 1;
  }
  return index < region || add_worker_edge(plan, index, target);
}

static bool region_needs_queue(const AudioRenderPlan *plan, int begin, int count) {
  int end = begin + count;
  int fan_in = begin + plan->ops[begin].worker_span;
  if (fan_in == end) {
    return false;
  }

  // A single fan-in followed by a chain has no downstream work to overlap.
  for (int i = begin; i < end - 1; i++) {
    size_t edge = plan->ops[i].worker_edge;
    if (edge == SIZE_MAX) {
      return true;
    }
    int target = i < fan_in ? fan_in : i + 1;
    for (; edge != SIZE_MAX; edge = plan->worker_edges[edge].next) {
      if (plan->worker_edges[edge].target != target) {
        return true;
      }
    }
  }
  return false;
}

void render_split_build(AudioRenderPlan *plan, RenderSplitMode mode) {
  plan->stage_count = 0;
  plan->worker_edge_count = 0;
  int stage_floor = 0;
  int region = -1;
  bool edges_ok = mode == RENDER_DEPENDENCIES;
  AudioRenderOp *batch = NULL;

  // The render walk emits producers first, so their stages are ready here.
  for (int i = 0; i < plan->len; i++) {
    AudioRenderOp *op = &plan->ops[i];
    const Node *node = op->node;
    int stage = stage_floor;
    op->worker_edge = SIZE_MAX;
    op->worker_deps = 0;
    op->worker_region = 0;
    op->worker_span = 0;

    // Keep unmarked kernels and direct bus writes in serial plan order.
    if (!node->worker_safe || node->bus) {
      region = -1;
    } else if (region < 0) {
      region = i;
    }

    for (int input = 0; input < node->num_inputs && input < MAX_INPUTS; input++) {
      if (op->inputs[input] &&
          !add_dependency(plan, i, edges_ok && region >= 0 ? region : i,
                          op->inputs[input], &stage)) {
        edges_ok = false;
      }
    }
    for (const Node *source = node->mix_head; source; source = source->mix_next) {
      if (!add_dependency(plan, i, edges_ok && region >= 0 ? region : i,
                           source, &stage)) {
        edges_ok = false;
      }
    }

    if (node->bus) {
      stage = plan->stage_count;
      stage_floor = stage + 1;
    }
    op->dsp_stage = stage;
    if (stage >= plan->stage_count) {
      plan->stage_count = stage + 1;
    }

    if (region < 0) {
      batch = NULL;
      continue;
    }
    plan->ops[region].worker_region++;
    if (!batch || batch->dsp_stage != stage) {
      batch = op;
    }
    batch->worker_span++;
  }

  for (int i = 0; i < plan->len;) {
    AudioRenderOp *op = &plan->ops[i];
    int count = op->worker_region;
    if (!edges_ok || count < 2 || !region_needs_queue(plan, i, count)) {
      op->worker_region = 0;
    }
    i += count > 0 ? count : 1;
  }
}

void render_plan_free(AudioRenderPlan *plan) {
  free(plan->worker_edges);
  free(plan->ops);
  *plan = (AudioRenderPlan){0};
}
