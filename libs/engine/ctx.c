#include "./ctx.h"
#include "./node.h"
#include <stdio.h>
#include <stdlib.h>

Ctx ctx = {};
static double scope_ring[CTX_SCOPE_RING_SIZE * CTX_SCOPE_CHANNELS];
static _Atomic uint32_t scope_write;

void init_ctx() {
  ctx.output_buf_capacity = BUF_SIZE;
  ctx.output_buf_frames = BUF_SIZE;
  ctx.output_buf =
      calloc((size_t)ctx.output_buf_capacity * LAYOUT, sizeof(double));

  ctx.main_vol = 0.25;
}

void audio_ctx_add(Node *node) {
  if (!node) {
    return;
  }
  node->write_to_output = true;
  node_group_state *ctx = &get_audio_ctx()->graph;
  node->next = NULL;

  if (ctx->head == NULL) {
    ctx->head = node;
    ctx->tail = node;
  } else {
    ctx->tail->next = node;
    ctx->tail = node;
  }
  audio_ctx_mark_dirty();
}

void audio_ctx_add_before(Node *target, Node *node) {
  if (!node) {
    return;
  }
  node->write_to_output = true;
  node_group_state *ctx = &get_audio_ctx()->graph;

  if (ctx->head == NULL) {
    node->next = NULL;
    ctx->head = node;
    ctx->tail = node;
    audio_ctx_mark_dirty();
    return;
  }

  Node *prev = NULL;
  Node *current = ctx->head;
  while (current != NULL && current != target) {
    prev = current;
    current = current->next;
  }

  if (current == NULL) {
    current = ctx->head;
    while (current->next != NULL) {
      current = current->next;
    }
    current->next = node;
    node->next = NULL;
    ctx->tail = node;
    audio_ctx_mark_dirty();
    return;
  }

  if (prev == NULL) {
    node->next = ctx->head;
    ctx->head = node;
    audio_ctx_mark_dirty();
    return;
  }

  node->next = prev->next;
  prev->next = node;
  audio_ctx_mark_dirty();
}

Ctx *get_audio_ctx() { return &ctx; }

int ctx_sample_rate() { return ctx.sample_rate; }

double ctx_spf() { return ctx.spf; }

double *ctx_main_out() { return ctx.output_buf; }
int ctx_main_out_size() { return ctx.output_buf_capacity; }
int ctx_main_out_frames() { return ctx.output_buf_frames; }
int ctx_main_scope_read(double *dst, int max_frames) {
  if (!dst || max_frames <= 0)
    return 0;

  uint32_t end = atomic_load_explicit(&scope_write, memory_order_acquire);
  int count =
      max_frames < CTX_SCOPE_RING_SIZE ? max_frames : CTX_SCOPE_RING_SIZE;
  uint32_t start = end - (uint32_t)count;
  for (int i = 0; i < count; i++) {
    uint32_t source = (start + (uint32_t)i) & (CTX_SCOPE_RING_SIZE - 1);
    dst[(size_t)i * CTX_SCOPE_CHANNELS] =
        scope_ring[source * CTX_SCOPE_CHANNELS];
    dst[(size_t)i * CTX_SCOPE_CHANNELS + 1] =
        scope_ring[source * CTX_SCOPE_CHANNELS + 1];
  }
  return count;
}

void ctx_main_scope_publish(Ctx *audio_ctx, int frames) {
  if (!audio_ctx || !audio_ctx->output_buf || frames <= 0)
    return;

  static _Atomic uint32_t write_pos;
  uint32_t pos = atomic_load_explicit(&write_pos, memory_order_relaxed);
  int count = frames < audio_ctx->output_buf_capacity
                  ? frames
                  : audio_ctx->output_buf_capacity;
  for (int i = 0; i < count; i++) {
    uint32_t target = (pos + (uint32_t)i) & (CTX_SCOPE_RING_SIZE - 1);
    scope_ring[target * CTX_SCOPE_CHANNELS] =
        audio_ctx->main_vol * audio_ctx->output_buf[(size_t)i * LAYOUT];
    scope_ring[target * CTX_SCOPE_CHANNELS + 1] =
        audio_ctx->main_vol *
        audio_ctx->output_buf[(size_t)i * LAYOUT + 1];
  }
  atomic_store_explicit(&write_pos, pos + (uint32_t)count,
                        memory_order_release);
  atomic_store_explicit(&scope_write, pos + (uint32_t)count,
                        memory_order_release);
}
void set_main_vol(double vol) { ctx.main_vol = vol; }

void audio_ctx_mark_dirty(void) { ctx.graph.generation++; }
