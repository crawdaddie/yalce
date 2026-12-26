#include "render_split.h"

static int after_source(const AudioRenderPlan *plan, const Node *source,
                        int stage) {
  int index = render_plan_index(plan, source);
  if (index < 0 || plan->ops[index].dsp_stage < stage) {
    return stage;
  }
  return plan->ops[index].dsp_stage + 1;
}

void render_split_build(AudioRenderPlan *plan) {
  plan->stage_count = 0;
  int stage_floor = 0;
  AudioRenderOp *batch = NULL;

  // The render walk emits producers first, so their stages are ready here.
  for (int i = 0; i < plan->len; i++) {
    AudioRenderOp *op = &plan->ops[i];
    const Node *node = op->node;
    int stage = stage_floor;

    for (int input = 0; input < node->num_inputs && input < MAX_INPUTS;
         input++) {
      if (op->inputs[input]) {
        stage = after_source(plan, op->inputs[input], stage);
      }
    }
    for (const Node *source = node->mix_head; source;
         source = source->mix_next) {
      stage = after_source(plan, source, stage);
    }

    // Direct bus writes can alias another op's output. Isolate them in order.
    if (node->bus) {
      stage = plan->stage_count;
      stage_floor = stage + 1;
    }

    op->dsp_stage = stage;
    if (stage >= plan->stage_count) {
      plan->stage_count = stage + 1;
    }

    // Keep unmarked kernels and direct bus writes in serial plan order.
    op->worker_span = 0;
    if (!node->worker_safe || node->bus) {
      batch = NULL;
      continue;
    }
    if (!batch || batch->dsp_stage != stage) {
      batch = op;
    }
    batch->worker_span++;
  }
}
