// Compile against each engine's own headers. Keep the DSP identical.
#include "libs/engine/engine_core.h"
#if __has_include("libs/engine/render_workers.h")
#include "libs/engine/render_workers.h"
#define HAS_WORKERS 1
#endif
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

enum { VOICES = 32, RATE = 48000, FRAMES = 256, BLOCKS = 4096, WARMUP = 64 };
typedef struct {
  Node node;
  double samples[FRAMES];
  double phase, step;
} Unit;

static Unit voices[VOICES][4], mix, output;
static long times[BLOCKS];

static void process(void *raw, void *state, void *inputs, int begin, int end,
                    double spf) {
  Unit *u = raw;
  Node **in = inputs;
  for (int i = begin; i < end; i++) {
    double x = 0.;
    switch (u->node.num_inputs) {
    case 0:
      u->phase += u->step;
      x = sin(u->phase) + 0.3 * sin(2.01 * u->phase);
      break;
    case 1:
      u->phase += u->step * (in[0]->output.buf[i] - u->phase);
      x = tanh(u->phase);
      break;
    default:
      for (int j = 0; j < u->node.num_inputs; j++) {
        x += in[j]->output.buf[i];
      }
      x /= u->node.num_inputs;
    }
    u->samples[i] = x;
  }
}

static void setup(Unit *u, double step) {
  u->node.block_perform = process;
  u->node.output = (Signal){1, FRAMES, u->samples};
  u->step = step;
#ifdef HAS_WORKERS
  u->node.worker_safe = true;
#endif
}

static long now(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return t.tv_sec * 1000000000L + t.tv_nsec;
}

static int compare(const void *a, const void *b) {
  long x = *(const long *)a, y = *(const long *)b;
  return (x > y) - (x < y);
}

int main(void) {
  init_ctx();
#ifdef HAS_WORKERS
  render_workers_init();
#endif
  const char *cross = getenv("CROSS_VOICE");
  setup(&mix, 0.);
  setup(&output, 0.5);
  for (int i = 0; i < VOICES; i++) {
    Unit *v = voices[i];
    setup(v, 2. * M_PI * (110 + 9 * i) / RATE);
    setup(v + 1, 0.12);
    setup(v + 2, 0.65);
    setup(v + 3, 0.);
    for (int j = 1; j <= 2; j++) {
      node_connect_input(0, &v[j].node, &v[0].node);
      node_connect_input(j - 1, &v[3].node, &v[j].node);
    }
    // Cross-voice inputs keep this graph on the general ready queue.
    if (cross && cross[0] == '1' && i > 0) {
      node_connect_input(2, &v[3].node, &voices[i - 1][0].node);
    }
    node_connect_input(i, &mix.node, &v[3].node);
  }
  node_connect_input(0, &output.node, &mix.node);
  audio_ctx_add(&output.node);
  Ctx *ctx = get_audio_ctx();
  ctx->sample_rate = RATE;
  ctx->spf = 1. / RATE;
  clock_t cpu = 0;
  int misses = 0;
  for (int i = 0; i < WARMUP + BLOCKS; i++) {
    if (i == WARMUP) {
      cpu = clock();
    }
    long start = now();
    user_ctx_callback(ctx, i * FRAMES, FRAMES, ctx->spf);
    long elapsed = now() - start;
    if (i < WARMUP) {
      continue;
    }
    times[i - WARMUP] = elapsed;
    misses += elapsed * RATE > FRAMES * 1000000000L;
    assert(fwrite(ctx->output_buf, sizeof(double), FRAMES * LAYOUT, stdout)
           == FRAMES * LAYOUT);
  }
  double seconds = (double)(clock() - cpu) / CLOCKS_PER_SEC;
  assert(ctx->render_plan.len == VOICES * 4 + 2);
  qsort(times, BLOCKS, sizeof(long), compare);
  fprintf(stderr, "median=%.2fus p999=%.2fus max=%.2fus cpu=%.3fs misses=%d\n",
          times[BLOCKS / 2] / 1e3, times[BLOCKS * 999 / 1000] / 1e3,
          times[BLOCKS - 1] / 1e3, seconds, misses);
}
