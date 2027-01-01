#include "render_split.h"
#include <stdlib.h>

static bool add_worker_edge(AudioRenderPlan *plan, int source, int target) {
  // Targets are visited in order. Repeated inputs share one dependency.
  size_t head = plan->ops[source].worker_edge;
  if (head != SIZE_MAX && plan->worker_edges[head].target == target) {
    return true;
  }
  if (plan->worker_edge_count == plan->worker_edge_capacity) {
    if (plan->fixed) {
      return false;
    }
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

// Only collapse repeated voice graphs when they can fill the default pool.
static void group_voices(AudioRenderPlan *plan, int begin, int count, int roots) {
  if (roots < DEFAULT_AUDIO_WORKERS + 1) {
    return;
  }
  AudioRenderOp *ops = plan->ops + begin;
  int width = ops[1].worker_ready;
  int join = ops[roots - 1].worker_ready + width;
  if (join >= count || ops[join].worker_deps != roots) {
    return;
  }

  // Every edge stays within its voice or feeds the shared mixer.
  for (int group = 0; group < roots; group++) {
    int start = ops[group].worker_ready;
    if (start != group * width) {
      return;
    }
    for (int i = start; i < start + width; i++) {
      for (size_t e = ops[i].worker_edge; e != SIZE_MAX;
           e = plan->worker_edges[e].next) {
        int target = plan->worker_edges[e].target - begin;
        if (target >= start + width && target != join) {
          return;
        }
      }
    }
  }

  // Only a linear tail can run as serial ops after the barrier.
  for (int i = join; i < count - 1; i++) {
    size_t edge = ops[i].worker_edge;
    if (edge == SIZE_MAX || plan->worker_edges[edge].next != SIZE_MAX ||
        plan->worker_edges[edge].target != begin + i + 1) {
      return;
    }
  }
  ops->worker_region = join;
  ops->worker_group_size = width;
  ops->worker_chains = roots;
}

// Each root and each extra fork output can supply one runnable lane.
static void plan_region(AudioRenderPlan *plan, int begin, int count) {
  AudioRenderOp *ops = plan->ops + begin;
  int roots = 0, forks = 0;
  int join = count;
  for (int i = 0; i < count; i++) {
    if (!ops[i].worker_deps) {
      ops[roots++].worker_ready = i;
    } else if (ops[i].worker_deps > 1 && join == count) {
      join = i;
    }
    size_t edge = ops[i].worker_edge;
    while (edge != SIZE_MAX && plan->worker_edges[edge].next != SIZE_MAX) {
      forks++;
      edge = plan->worker_edges[edge].next;
    }
  }

  if (roots == count) {
    // Global stages can differ because of producers outside the region.
    ops->worker_span = count;
    ops->worker_region = 0;
    return;
  }
  ops->worker_lanes = roots + forks;
  if (forks) {
    group_voices(plan, begin, count, roots);
    return;
  }
  if (roots < 2) {
    return;
  }

  // All roots converge at one mixer. Leave it and its effects on the callback.
  if (join < count) {
    if (ops[join].worker_deps != roots) {
      return;
    }
    for (int i = join + 1; i < count; i++) {
      size_t edge = ops[i - 1].worker_edge;
      if (edge == SIZE_MAX || plan->worker_edges[edge].target != begin + i) {
        return;
      }
    }
    ops->worker_region = join;
  }
  ops->worker_chains = roots;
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
    op->worker_chains = 0;
    op->worker_group_size = 0;
    op->worker_lanes = 0;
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
    } else {
      plan_region(plan, i, count);
    }
    i += count > 0 ? count : 1;
  }
}

void render_plan_free(AudioRenderPlan *plan) {
  if (plan->fixed) {
    return;
  }
  free(plan->path);
  free(plan->index);
  free(plan->worker_edges);
  free(plan->ops);
  *plan = (AudioRenderPlan){0};
}
