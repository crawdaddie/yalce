#include <assert.h>
#include <stdlib.h>
#include <unistd.h>
#include <stdbool.h>
#include <pthread.h>
#include <sndfile.h>
#include <time.h>

static bool block_open;
static bool opener_entered;
static bool fail_write;
static bool block_write;
static bool writer_entered;
static pthread_mutex_t disk_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t disk_ready = PTHREAD_COND_INITIALIZER;

static sf_count_t test_disk_write(SNDFILE *file, const double *samples,
                                   sf_count_t frames) {
  pthread_mutex_lock(&disk_mutex);
  writer_entered = true;
  pthread_cond_signal(&disk_ready);
  while (block_write) {
    pthread_cond_wait(&disk_ready, &disk_mutex);
  }
  pthread_mutex_unlock(&disk_mutex);
  return fail_write ? 0 : sf_writef_double(file, samples, frames);
}
static SNDFILE *test_open_fd(int fd, int mode, SF_INFO *info, int close_desc) {
  pthread_mutex_lock(&disk_mutex);
  opener_entered = true;
  pthread_cond_signal(&disk_ready);
  while (block_open) {
    pthread_cond_wait(&disk_ready, &disk_mutex);
  }
  pthread_mutex_unlock(&disk_mutex);
  return sf_open_fd(fd, mode, info, close_desc);
}
#define sf_open_fd test_open_fd
#define sf_writef_double test_disk_write
// Deterministic dispatch calibration, independent of host scheduling.
static double probe_time, probe_step;
static double probe_clock(void) { return probe_time += probe_step; }
#define audio_clock_now probe_clock
static bool fail_plan_growth;
static void *plan_realloc(void *ptr, size_t size) {
  return fail_plan_growth ? NULL : realloc(ptr, size);
}
#define realloc plan_realloc
#include "../engine_core.c"
#undef realloc
#undef audio_clock_now
#include "../ctx.c"
#include "../audio_instructions.c"

char *ylc_string_alloc(int32_t size) { return malloc(size); }

static uint64_t sample_tick;
uint64_t get_current_sample(void) { return sample_tick; }
uint64_t get_tl_tick(void) { return sample_tick; }
void *get_current_task_token(void) { return NULL; }
bool task_is_muted(void *task) { return false; }

static bool arm_take(_String filename, Node *node) {
  return record_open(filename, 0., node, RECORD_PREPARED, RECORD_NAMED);
}

static _String path_string(const char *path) {
  return (_String){.chars = path, .size = (int32_t)strlen(path)};
}

static void read_take(const char *path, int channels, int frames,
                       const double *expected) {
  SF_INFO info = {0};
  SNDFILE *file = sf_open(path, SFM_READ, &info);
  assert(file && info.channels == channels && info.frames == frames);
  assert(info.samplerate == ctx.sample_rate);
  double samples[BUF_SIZE * 3];
  assert(sf_readf_double(file, samples, frames) == frames);
  for (int i = 0; i < frames * channels; i++) {
    assert(fabs(samples[i] - expected[i]) < 1e-6);
  }
  assert(sf_close(file) == 0);
}

static int rendered;
static void source_frame(void *raw, void *state, void *inputs, int frame,
                          double spf) {
  Node *node = raw;
  rendered++;
  for (int ch = 0; ch < node->output.layout; ch++) {
    node->output.buf[frame * node->output.layout + ch] = (frame + ch + 1) * 0.1;
  }
}

static void tone_frame(void *raw, void *state, void *inputs, int frame,
                         double spf) {
  ((Node *)raw)->output.buf[frame] = 0.5;
}

static void test_render_plan_trace(void) {
  Node right = {.meta = "right", .frame_perform = tone_frame};
  Node left = {.meta = "left", .frame_perform = tone_frame, .mix_next = &right};
  Node mix = {.meta = "mix", .block_perform = mix_bus_perform, .mix_head = &left};
  Node output = {.meta = "output", .write_to_output = true};
  node_connect_input(0, &output, &mix);
  node_connect_input(1, &output, &left);

  Ctx graph = {.graph = {.head = &output, .tail = &output, .generation = 1}};
  render_plan_build(&graph, NULL, 0);
  assert(graph.render_plan.len == 4 && graph.render_plan.stage_count == 3);
  FILE *trace = tmpfile();
  assert(trace);
  trace_render_plan(trace, &graph.render_plan, 1, &output);
  rewind(trace);

  char line[128];
  assert(fgets(line, sizeof(line), trace) && strstr(line, "recorder source changed"));
  assert(fgets(line, sizeof(line), trace) && strstr(line, "#0 left dsp-stage=0"));
  assert(fgets(line, sizeof(line), trace) && strstr(line, "#1 right dsp-stage=0"));
  assert(fgets(line, sizeof(line), trace) && strstr(line, "#2 mix mix=#0 mix=#1 dsp-stage=1"));
  assert(fgets(line, sizeof(line), trace) &&
         strstr(line, "#3 output in[0]=#2 in[1]=#0 ->main ->recorder dsp-stage=2"));
  fclose(trace);

  Node following = {.frame_perform = tone_frame};
  Node writer = {.bus = &mix, .next = &following, .worker_safe = true};
  output.next = &writer;
  graph.graph.tail = &following;
  audio_engine_mark_dirty(&graph);
  render_plan_build(&graph, NULL, 0);
  assert(graph.render_plan.stage_count == 5);
  assert(graph.render_plan.ops[4].node == &writer);
  assert(graph.render_plan.ops[4].dsp_stage == 3);
  assert(graph.render_plan.ops[4].worker_span == 0);
  assert(graph.render_plan.ops[5].node == &following);
  assert(graph.render_plan.ops[5].dsp_stage == 4);
  render_plan_free(&graph.render_plan);
}

static void worker_probe(void *raw, void *state, void *inputs, int begin,
                         int end, double spf) {
  Node *node = raw;
  double sample = *(double *)state;
  for (int i = begin; i < end; i++) {
    node->output.buf[i] = sample;
  }
}

enum { CLAIM_JOBS = 12 };
typedef struct {
  pthread_mutex_t lock;
  pthread_cond_t ready;
  int seen[CLAIM_JOBS];
  int completed;
} ClaimProbe;

static void check_claim(void *raw, int index) {
  ClaimProbe *probe = raw;
  pthread_mutex_lock(&probe->lock);
  if (index == 0) {
    // Workers must be able to finish the batch while the callback is occupied.
    struct timespec deadline;
    assert(clock_gettime(CLOCK_REALTIME, &deadline) == 0);
    deadline.tv_sec += 2;
    while (probe->completed < CLAIM_JOBS - 1) {
      assert(pthread_cond_timedwait(&probe->ready, &probe->lock, &deadline) == 0);
    }
  }
  probe->seen[index]++;
  probe->completed++;
  pthread_cond_signal(&probe->ready);
  pthread_mutex_unlock(&probe->lock);
}

static void check_branch(void *raw, int index) {
  ClaimProbe *probe = raw;
  struct timespec deadline;
  assert(clock_gettime(CLOCK_REALTIME, &deadline) == 0);
  deadline.tv_sec += 2;

  pthread_mutex_lock(&probe->lock);
  if (index == 0) {
    while (!probe->seen[2]) {
      assert(pthread_cond_timedwait(&probe->ready, &probe->lock, &deadline) == 0);
    }
  }
  probe->seen[index]++;
  if (index == 1) {
    assert(probe->seen[0] == 1 && probe->seen[2] == 1 && probe->seen[3] == 0);
  }
  pthread_cond_broadcast(&probe->ready);
  if (index == 2) {
    while (!probe->seen[1]) {
      assert(pthread_cond_timedwait(&probe->ready, &probe->lock, &deadline) == 0);
    }
  }
  pthread_mutex_unlock(&probe->lock);
}

static void test_voice_groups(void) {
  enum { VOICES = DEFAULT_AUDIO_WORKERS + 1, WIDTH = 4, OPS = VOICES * WIDTH };
  Node nodes[OPS + 2] = {0};
  Node *mix = &nodes[OPS], *out = mix + 1;
  for (int i = 0; i < OPS + 2; i++) {
    nodes[i].worker_safe = true;
    nodes[i].frame_perform = tone_frame;
  }
  for (int i = 0; i < VOICES; i++) {
    Node *v = nodes + i * WIDTH;
    node_connect_input(0, v + 1, v);
    node_connect_input(0, v + 2, v);
    node_connect_input(0, v + 3, v + 1);
    node_connect_input(1, v + 3, v + 2);
    node_connect_input(i, mix, v + 3);
  }
  node_connect_input(0, out, mix);
  Ctx graph = {.graph = {.head = out, .tail = out}};
  AudioRenderPlan *plan = &graph.render_plan;
  assert(render_plan_build(&graph, NULL, 0));
  render_split_build(plan, RENDER_DEPENDENCIES);
  assert(plan->ops[0].worker_region == OPS);
  assert(plan->ops[0].worker_chains == VOICES);
  assert(plan->ops[0].worker_group_size == WIDTH);

  // A cross-voice input requires the dependency queue.
  node_connect_input(1, nodes + WIDTH + 1, nodes);
  assert(render_plan_build(&graph, NULL, 0));
  render_split_build(plan, RENDER_DEPENDENCIES);
  assert(plan->ops[0].worker_region == OPS + 2);
  assert(!plan->ops[0].worker_chains);
  render_plan_free(plan);
}

static void test_ready_branches(void) {
  enum { OPS = 4 };
  Node nodes[OPS];
  for (int i = 0; i < OPS; i++) {
    nodes[i] = (Node){.frame_perform = tone_frame, .worker_safe = true};
  }
  node_connect_input(0, &nodes[1], &nodes[0]);
  node_connect_input(1, &nodes[1], &nodes[0]);
  node_connect_input(0, &nodes[3], &nodes[2]);
  node_connect_input(1, &nodes[3], &nodes[0]);
  nodes[1].next = &nodes[3];
  Ctx graph = {.graph = {.head = &nodes[1], .tail = &nodes[3], .generation = 1}};
  render_plan_build(&graph, NULL, 0);
  render_split_build(&graph.render_plan, RENDER_DEPENDENCIES);
  assert(graph.render_plan.ops[0].worker_region == OPS);

  ClaimProbe claims = {.lock = PTHREAD_MUTEX_INITIALIZER,
                       .ready = PTHREAD_COND_INITIALIZER};
  assert(render_workers_graph(&graph.render_plan, 0, OPS, check_branch, &claims));
  for (int i = 0; i < OPS; i++) {
    assert(claims.seen[i] == 1);
  }
  // Removing the fork leaves two chains even with a repeated input.
  node_connect_input(1, &nodes[3], NULL);
  Node mix = {.worker_safe = true, .frame_perform = tone_frame};
  Node tail = {.worker_safe = true, .frame_perform = tone_frame};
  mix.mix_head = &nodes[1];
  nodes[1].mix_next = &nodes[3];
  node_connect_input(0, &tail, &mix);
  graph.graph.head = graph.graph.tail = &tail;
  render_plan_build(&graph, NULL, 0);
  render_split_build(&graph.render_plan, RENDER_DEPENDENCIES);
  assert(graph.render_plan.len == OPS + 2);
  assert(graph.render_plan.ops[0].worker_region == OPS);
  assert(graph.render_plan.ops[1].worker_deps == 1);
  assert(graph.render_plan.ops[0].worker_chains == 2);
  memset(claims.seen, 0, sizeof(claims.seen));
  assert(render_workers_graph(&graph.render_plan, 0, OPS, check_branch, &claims));
  for (int i = 0; i < OPS; i++) {
    assert(claims.seen[i] == 1);
  }
  pthread_cond_destroy(&claims.ready);
  pthread_mutex_destroy(&claims.lock);
  render_plan_free(&graph.render_plan);
}

static void *build_deep_plan(void *unused) {
  assert(render_plan_build(&ctx, NULL, 0));
  assert(ctx.render_plan.len == LIVE_RENDER_OPS);
  return NULL;
}

static void test_mix_block(void) {
  double mono[] = {1., 2., 3.};
  double stereo[] = {1., 2., 3., 4.};
  Node ended = {.output = {1, 3, mono}, .trig_end = true};
  Node left = {.output = {1, 3, mono}, .mix_next = &ended};
  Node right = {.output = {2, 2, stereo}, .mix_next = &left};
  Node target = {.num_inputs = 1, .output.layout = 2};
  Node *bus = play_into_mix_bus(&target, 0, &right);
  assert(bus && bus->block_perform);
  bus->mix_head = &right;
  for (int i = 0; i < 10; i++) {
    bus->output.buf[i] = -1.;
  }
  bus->block_perform(bus, NULL, NULL, 1, 4, ctx.spf);
  const double expected[] = {-1., -1., 5., 6., 3., 3., 0., 0., -1., -1.};
  assert(!memcmp(expected, bus->output.buf, sizeof(expected)));
  // Reordering these sources would round away the last contribution.
  stereo[0] = stereo[1] = 1e20;
  mono[0] = -1e20;
  ended.trig_end = false;
  ended.output.buf = (double[]){1.};
  ended.output.size = 1;
  bus->block_perform(bus, NULL, NULL, 0, 1, ctx.spf);
  assert(bus->output.buf[0] == 1. && bus->output.buf[1] == 1.);
  free(target.mix_buses);
  free(bus);
}

static void test_plan_storage(void) {
  enum { VOICES = 128 };
  Node voices[VOICES] = {0}, stages[VOICES] = {0};
  Node mix = {.worker_safe = true, .block_perform = worker_probe};
  ctx.graph = (node_group_state){.head = &mix, .tail = &mix, .generation = 1};
  AudioRenderPlan *plan = &ctx.render_plan;
  AudioRenderOp *ops = plan->ops;
  AudioRenderEdge *edges = plan->worker_edges;
  int *index = plan->index;

  fail_plan_growth = true;
  for (int i = 0; i < VOICES; i++) {
    voices[i] = (Node){.worker_safe = true, .block_perform = worker_probe};
    stages[i] = (Node){.worker_safe = true, .block_perform = worker_probe,
                       .mix_next = mix.mix_head};
    node_connect_input(0, &stages[i], &voices[i]);
    mix.mix_head = &stages[i];
    audio_ctx_mark_dirty();
    assert(render_plan_build(&ctx, NULL, 0));
    assert(plan->len == 2 * (i + 1) + 1);
    assert(plan->worker_edge_count == 2u * (i + 1));
    assert(plan->ops == ops && plan->worker_edges == edges && plan->index == index);
  }
  fail_plan_growth = false;
  assert(ops && index && edges);
  int limit = plan->capacity;
  Node *roots = calloc(limit + 1, sizeof(*roots));
  assert(roots);
  ctx.graph = (node_group_state){0};
  for (int i = 0; i < limit; i++) {
    audio_ctx_add(&roots[i]);
  }
  assert(render_plan_build(&ctx, NULL, 0) && plan->len == limit);
  audio_ctx_add(&roots[limit]);
  assert(!render_plan_build(&ctx, NULL, 0) && !plan->len);
  roots[limit].trig_end = true;
  assert(render_plan_build(&ctx, NULL, 0) && plan->len == limit);
  assert(ctx.graph.tail == &roots[limit - 1]);

  // A full dependency chain must fit a small callback stack.
  for (int i = 1; i < limit; i++) {
    node_connect_input(0, &roots[i - 1], &roots[i]);
  }
  pthread_attr_t attr;
  pthread_t callback;
  assert(!pthread_attr_init(&attr));
  assert(!pthread_attr_setstacksize(&attr, 128 * 1024));
  assert(!pthread_create(&callback, &attr, build_deep_plan, NULL));
  assert(!pthread_join(callback, NULL));
  pthread_attr_destroy(&attr);
  assert(plan->ops[0].node == &roots[limit - 1]);
  ctx.graph = (node_group_state){0};
  assert(render_plan_build(&ctx, NULL, 0));
  free(roots);
}

static void test_worker_render(void) {
  enum { VOICES = 8, FRAMES = BUF_SIZE };
  double values[VOICES] = {1e20, -1e20, [VOICES - 1] = 1.};
  double samples[VOICES][FRAMES] = {0};
  Node voices[VOICES] = {0};
  for (int i = 0; i < VOICES; i++) {
    voices[i] = (Node){
        .block_perform = worker_probe,
        .state_ptr = &values[i],
        .output = {.layout = 1, .size = FRAMES, .buf = samples[i]},
        .write_to_output = true,
        .worker_safe = true,
        .next = i + 1 < VOICES ? &voices[i + 1] : NULL,
    };
  }

  double expected[FRAMES * LAYOUT];
  node_group_state graph = {.head = voices, .tail = &voices[VOICES - 1], .generation = 1};
  Ctx offline = {.output_buf = expected, .graph = graph};
  voices[VOICES - 1].frame_offset = 2;
  audio_engine_render(&offline, FRAMES, ctx.spf);
  render_plan_free(&offline.render_plan);
  assert(expected[0] == 0. && expected[2 * LAYOUT] == 1.);

  // Repeat on the live render entry point, including cached-plan reuse.
  assert(setenv("YLC_AUDIO_WORKERS", "2", 1) == 0);
  render_workers_init();
  assert(render_workers_active());
  test_plan_storage();
  test_voice_groups();
  test_ready_branches();
  ClaimProbe claims = {.lock = PTHREAD_MUTEX_INITIALIZER,
                       .ready = PTHREAD_COND_INITIALIZER};
  assert(render_workers_run(CLAIM_JOBS, check_claim, &claims));
  assert(claims.completed == CLAIM_JOBS);
  for (int i = 0; i < CLAIM_JOBS; i++) {
    assert(claims.seen[i] == 1);
  }
  pthread_cond_destroy(&claims.ready);
  pthread_mutex_destroy(&claims.lock);
  ctx.graph = graph;
  assert(setenv("YLC_AUDIO_PROFILE", "1", 1) == 0);
  audio_profile_init();
  AudioProfileSample sample;
  // A small but costly batch should switch after a faster parallel trial.
  for (int i = 0; i < 8; i++) {
    probe_step = i < 3 ? 0.0001 : 0.00004;
    audio_profile_begin(&sample);
    audio_engine_render(&ctx, 32, ctx.spf);
    audio_profile_end(32, ctx.spf);
    assert(sample.batches == (i >= 3));
    assert(sample.skipped == (i < 3));
    assert(sample.jobs + sample.helper_jobs[0] + sample.helper_jobs[1] == VOICES);
  }

  for (int repeat = 0; repeat < 16; repeat++) {
    voices[VOICES - 1].frame_offset = 2;
    audio_profile_begin(&sample);
    audio_engine_render(&ctx, FRAMES, ctx.spf);
    audio_profile_end(FRAMES, ctx.spf);
    assert(sample.batches == 1);
    assert(sample.jobs + sample.helper_jobs[0] + sample.helper_jobs[1] == VOICES);
    assert(ctx.render_plan.ops[0].worker_span == VOICES);
    assert(ctx.render_plan.ops[0].worker_region == 0);
    assert(memcmp(expected, ctx.output_buf, sizeof(expected)) == 0);
  }
  ctx.graph = (node_group_state){0};
  assert(render_plan_build(&ctx, NULL, 0));
}

int init_audio(void) { return 0; }

static atomic_bool in_dsp;

static void hold_dsp(void *raw, void *state, void *inputs, int begin, int end,
                     double spf) {
  atomic_store(&in_dsp, true);
  while (atomic_load(&in_dsp)) {
    usleep(100);
  }
  assert(!((Node *)raw)->meta);
}

static void *render_first_block(void *unused) {
  user_ctx_callback(&ctx, 0, BUF_SIZE, ctx.spf);
  return NULL;
}

static void test_live_edits(void) {
  Node input = {0}, other = {0}, voice = {0}, target = {0};
  double samples[2][BUF_SIZE] = {0};
  Node replacement = {.meta = "new", .worker_safe = true,
                      .frame_perform = tone_frame,
                      .output = {1, BUF_SIZE, samples[0]}};
  target.worker_safe = true;
  target.block_perform = hold_dsp;
  target.output = (Signal){1, BUF_SIZE, samples[1]};
  set_input_buf_immediate(0, &input, &voice);
  pipe_into(&target, 0, &voice);
  assert(voice.connections[0].source_node_index == (uintptr_t)&input);
  assert(target.connections[0].source_node_index == (uintptr_t)&voice);

  // Hold a real worker batch open while the producer submits both edits.
  play_node(&replacement);
  play_node(&target);
  enum { EXTRA = SERIAL_OP_FRAMES / BUF_SIZE };
  Node extra[EXTRA] = {0};
  for (int i = 0; i < EXTRA; i++) {
    extra[i].worker_safe = true;
    play_node(&extra[i]);
  }
  pthread_t callback;
  alarm(5);
  assert(pthread_create(&callback, NULL, render_first_block, NULL) == 0);
  while (!atomic_load(&in_dsp)) {
    usleep(100);
  }
  assert(ctx.render_plan.ops[0].worker_span == 2 + EXTRA);
  unsigned generation = ctx.graph.generation;
  set_input_buf_immediate(0, &other, &voice);
  node_replace(&target, &replacement);
  assert(ctx.graph.generation == generation);
  assert(!target.meta && voice.connections[0].source_node_index == (uintptr_t)&input);
  atomic_store(&in_dsp, false);
  assert(pthread_join(callback, NULL) == 0);
  alarm(0);

  user_ctx_callback(&ctx, BUF_SIZE, BUF_SIZE, ctx.spf);
  assert(target.meta == replacement.meta && target.write_to_output);
  assert(target.output.buf == replacement.output.buf);
  assert(!ctx.render_plan.ops[0].worker_span && !ctx.render_plan.ops[1].worker_span);
  assert(ctx.output_buf[0] == 1.);
  assert(voice.connections[0].source_node_index == (uintptr_t)&other);
  assert(ctx.render_plan.built_generation == ctx.graph.generation);

  pipe_into(&target, 0, &voice);
  assert(!target.num_inputs);
  user_ctx_callback(&ctx, 2 * BUF_SIZE, BUF_SIZE, ctx.spf);
  assert(target.connections[0].source_node_index == (uintptr_t)&voice);

  play_node(&target);
  play_into(&target, &voice);
  play_into(&target, &voice);
  assert(target.connections[0].source_node_index == (uintptr_t)&voice);
  process_audio_events_pre(3 * BUF_SIZE, BUF_SIZE, &ctx.msg_queue);
  Node *bus = (Node *)target.connections[0].source_node_index;
  assert(ctx.graph.head == &replacement && replacement.next == &target && target.next == extra);
  assert(bus->mix_head == &voice && !voice.mix_next);
  process_audio_events_post();
  set_input_buf_immediate(0, NULL, &target);
  user_ctx_callback(&ctx, 4 * BUF_SIZE, BUF_SIZE, ctx.spf);
  assert(!target.connections[0].source_node_index);

  play_into(&target, &other);
  user_ctx_callback(&ctx, 5 * BUF_SIZE, BUF_SIZE, ctx.spf);
  assert(bus->mix_head == &other && !other.mix_next);
  free(target.mix_buses);
  free(bus);
  ctx.graph = (node_group_state){0};
  assert(render_plan_build(&ctx, NULL, 0));
}

static void end_voice(void *raw, void *state, void *inputs, int frame, double spf) {
  Node *node = raw;
  node->output.buf[frame] = 0.25;
  node->trig_end = true;
}

static void test_plan_recovery(void) {
  double samples[BUF_SIZE] = {0};
  Node voice = {.frame_perform = end_voice, .worker_safe = true,
                .output = {1, BUF_SIZE, samples}};
  audio_ctx_add(&voice);
  user_ctx_callback(&ctx, 0, BUF_SIZE, ctx.spf);
  assert(ctx.output_buf[0] == 0.25);
  user_ctx_callback(&ctx, BUF_SIZE, BUF_SIZE, ctx.spf);
  assert(!ctx.render_plan.len && !ctx.graph.head && !ctx.graph.tail);

  Node left = {.frame_perform = tone_frame, .output = {1, BUF_SIZE, samples}};
  audio_ctx_add(&left);
  Ctx offline = {.graph = ctx.graph};
  fail_plan_growth = true;
  assert(!render_plan_build(&offline, NULL, 0));
  assert(offline.render_plan.built_generation != offline.graph.generation);
  fail_plan_growth = false;

  Node right = {0};
  node_connect_input(0, &left, &right);
  node_connect_input(0, &right, &left);
  AudioProfileSample sample;
  audio_profile_begin(&sample);
  audio_engine_render(&ctx, BUF_SIZE, ctx.spf);
  audio_profile_end(BUF_SIZE, ctx.spf);
  assert(sample.rebuilds == 1 && sample.rejected_plans == 1);
  assert(!ctx.render_plan.len && !ctx.output_buf[0]);
  assert(ctx.render_plan.built_generation != ctx.graph.generation);
  node_connect_input(0, &right, NULL);
  audio_engine_render(&ctx, BUF_SIZE, ctx.spf);
  assert(ctx.render_plan.len == 1 && ctx.output_buf[0] == 0.5);
  ctx.graph = (node_group_state){0};
  assert(render_plan_build(&ctx, NULL, 0));
}

int main(void) {
  double stereo[] = {1., 2., 3., 4.};
  double mono[] = {5., 6.};
  write_to_dac(2, stereo, 1, mono, 1, 2);
  assert(stereo[0] == 6. && stereo[1] == 7. && stereo[2] == 9. && stereo[3] == 10.);
  write_to_dac(2, stereo, 2, stereo, 1, 2);
  assert(stereo[0] == 12. && stereo[1] == 14. && stereo[2] == 18. && stereo[3] == 20.);

  test_render_plan_trace();

  char path[] = "/tmp/ylc-recorder-XXXXXX";
  int fd = mkstemp(path);
  assert(fd >= 0 && close(fd) == 0);
  _String filename = path_string(path);
  init_ctx();
  ctx.sample_rate = 48000;
  ctx.spf = 1. / ctx.sample_rate;
  test_mix_block();
  test_worker_render();
  test_live_edits();
  test_plan_recovery();
  assert(record_init());
  double *capture_pool = recorder.samples;

  // Zero duration records until explicitly stopped; main gain is included.
  const double input[] = {1., -0.5, 0.5, -1.};
  const double main_expected[] = {0.25, -0.125, 0.125, -0.25};
  assert(record_history_on());
  assert(record_start(filename, 0.) == 1);
  assert(record_start(filename, 0.) == 0);
  record_write(input, 2, 0.25);
  assert(record_finish());
  assert(recorder.samples == capture_pool);
  read_take(path, LAYOUT, 2, main_expected);
  assert(record_history_save());
  record_write(input, 2, 1.);
  assert(record_history_wait());
  _String history_path = record_history_path();
  read_take(history_path.chars, LAYOUT, 2, main_expected);
  assert(unlink(history_path.chars) == 0);
  free(history_path.chars);
  assert(record_history_off());

  double buffer[BUF_SIZE * 3] = {0};
  Node source = {.frame_perform = source_frame,
                 .output = {.layout = 3, .size = BUF_SIZE, .buf = buffer}};
  const double node_expected[] = {0.1, 0.2, 0.3, 0.2, 0.3, 0.4};
  assert(record_node_start(filename, &source));
  audio_engine_render(&ctx, 2, ctx.spf);
  assert(rendered == 2);
  for (int i = 0; i < 2 * LAYOUT; i++) {
    assert(ctx.output_buf[i] == 0.);
  }
  assert(record_finish());
  read_take(path, 3, 2, node_expected);
  audio_engine_render(&ctx, 2, ctx.spf);
  assert(rendered == 2);

  // A node already in the graph must be rendered only once.
  audio_ctx_add(&source);
  assert(record_node_start(filename, &source));
  double offline_samples[2 * LAYOUT] = {0};
  Ctx offline = {.output_buf = offline_samples};
  audio_engine_render(&offline, 2, ctx.spf);
  assert(rendered == 2);
  render_plan_free(&offline.render_plan);
  audio_engine_render(&ctx, 2, ctx.spf);
  assert(rendered == 4);
  assert(record_finish());
  read_take(path, 3, 2, node_expected);

  // Preserve the legacy finite recorder's exact frame limit.
  assert(record_start(filename, 1. / ctx.sample_rate) == 1);
  record_write(input, 2, 0.25);
  assert(record_finish());
  read_take(path, LAYOUT, 1, main_expected);
  assert(!record_node_start(filename, NULL));
  assert(record_start(filename, NAN) == 0);
  assert(record_start(filename, -1.) == 0);
  assert(record_finish());
  // RF64 is required for indefinite takes beyond ordinary WAV's size limit.
  assert(record_start(filename, 0.) == 1);
  record_write(input, 2, 1.);
  assert(record_finish());
  SF_INFO info = {0};
  SNDFILE *file = sf_open(path, SFM_READ, &info);
  assert(file && (info.format & SF_FORMAT_TYPEMASK) == SF_FORMAT_RF64);
  assert(sf_close(file) == 0);

  // Disk errors are reported by stop, rather than returning a successful take.
  fail_write = true;
  assert(record_start(filename, 0.) == 1);
  record_write(input, 2, 1.);
  assert(!record_finish());
  fail_write = false;

  // A stalled disk must not block capture; overflowing the queue fails the take.
  block_write = true;
  writer_entered = false;
  assert(record_start(filename, 0.) == 1);
  record_write(input, 2, 1.);
  pthread_mutex_lock(&disk_mutex);
  while (!writer_entered) {
    pthread_cond_wait(&disk_ready, &disk_mutex);
  }
  pthread_mutex_unlock(&disk_mutex);
  for (int i = 1; i <= RECORD_QUEUE_BLOCKS; i++) {
    record_write(input, 2, 1.);
  }
  pthread_mutex_lock(&disk_mutex);
  block_write = false;
  pthread_cond_signal(&disk_ready);
  pthread_mutex_unlock(&disk_mutex);
  assert(!record_finish());

  // Short constant buffers are padded, and finished nodes cannot repeat tails.
  double constant[] = {0.5};
  Node short_node = {.output = {.layout = 1, .size = 1, .buf = constant}};
  assert(record_node_start(filename, &short_node));
  audio_engine_render(&ctx, 2, ctx.spf);
  short_node.trig_end = true;
  audio_engine_render(&ctx, 2, ctx.spf);
  assert(record_finish());
  double ended[] = {0.5, 0., 0., 0.};
  read_take(path, 1, 4, ended);
  assert(!record_node_start(path_string("/not/a/directory/take.wav"), &source));
  assert(record_finish());
  char sliced_path[sizeof(path) + 1];
  snprintf(sliced_path, sizeof(sliced_path), "~%s", path);
  _String slice = {.chars = sliced_path, .offset = 1, .size = filename.size};
  assert(record_start(slice, 0.) == 1);
  record_write(input, 2, 0.25);
  assert(record_finish());
  read_take(path, LAYOUT, 2, main_expected);
  // Scheduled boundaries can split blocks and span multiple callbacks.
  sample_tick = 0;
  assert(arm_take(filename, NULL));
  assert(record_begin_at(9));
  assert(record_end_at(22));
  double block[8 * LAYOUT];
  for (int offset = 0; offset < 24; offset += 8) {
    sample_tick = offset;
    for (int frame = 0; frame < 8; frame++) {
      block[frame * LAYOUT] = (offset + frame) * 0.01;
      block[frame * LAYOUT + 1] = -(offset + frame) * 0.01;
    }
    record_write(block, 8, 1.);
  }
  assert(record_wait());
  double window[13 * LAYOUT];
  for (int frame = 0; frame < 13; frame++) {
    window[frame * LAYOUT] = (9 + frame) * 0.01;
    window[frame * LAYOUT + 1] = -(9 + frame) * 0.01;
  }
  read_take(path, LAYOUT, 13, window);

  // Recording deadlines use the same compensation as audio instructions.
  sample_tick = 0;
  assert(set_audio_offset(3) == 0);
  assert(arm_take(filename, NULL));
  assert(record_begin_at(1));
  assert(record_end_at(3));
  double compensated[] = {0.04, -0.04, 0.05, -0.05};
  for (int frame = 0; frame < 8; frame++) {
    block[frame * LAYOUT] = frame * 0.01;
    block[frame * LAYOUT + 1] = -frame * 0.01;
  }
  record_write(block, 8, 1.);
  assert(record_wait());
  read_take(path, LAYOUT, 2, compensated);
  assert(set_audio_offset(0) == 0);
  assert(!record_begin_at(0));
  // A note and capture start at the same sample, without leading block silence.
  sample_tick = 0;
  ctx.graph.head = NULL;
  ctx.graph.tail = NULL;
  audio_ctx_mark_dirty();
  double tone_samples[BUF_SIZE] = {0};
  Node tone = {.frame_perform = tone_frame,
               .output = {.layout = 1, .size = BUF_SIZE, .buf = tone_samples}};
  assert(arm_take(filename, NULL));
  assert(record_begin_at(3));
  assert(record_end_at(6));
  push_msg(&ctx.msg_queue, (audio_instruction){
      .type = NODE_ADD, .tick = 3, .payload.NODE_ADD = {.target = &tone}});
  user_ctx_callback(&ctx, sample_tick, 8, ctx.spf);
  record_write(ctx.output_buf, 8, 1.);
  assert(record_wait());
  double simultaneous[] = {0.5, 0.5, 0.5, 0.5, 0.5, 0.5};
  read_take(path, LAYOUT, 3, simultaneous);

  // An unplayed recorded node stays idle before its start and begins mid-block.
  double private_samples[BUF_SIZE] = {0};
  Node private_node = {.frame_perform = tone_frame,
      .output = {.layout = 1, .size = BUF_SIZE, .buf = private_samples}};
  assert(arm_take(filename, &private_node));
  assert(record_begin_at(3));
  assert(record_end_at(6));
  audio_engine_render(&ctx, 2, ctx.spf);
  assert(private_samples[0] == 0.);
  sample_tick = 2;
  audio_engine_render(&ctx, 6, ctx.spf);
  assert(private_samples[0] == 0. && private_samples[1] == 0.5);
  assert(record_wait());
  read_take(path, 1, 3, simultaneous);

  // A missed deadline fails explicitly instead of silently shifting the take.
  sample_tick = 10;
  assert(arm_take(filename, NULL));
  assert(!record_begin_at(9));
  assert(!record_wait());
  sample_tick = 0;
  assert(arm_take(filename, NULL));
  assert(record_begin());
  record_write(block, 8, 1.);
  assert(!record_end_at(3));
  assert(!record_wait());
  // The scheduler can start capture while the worker is still opening /tmp.
  sample_tick = 0;
  block_open = true;
  opener_entered = false;
  assert(record_main());
  assert(!record_main());
  assert(record_init() && recorder.samples == capture_pool);
  pthread_mutex_lock(&disk_mutex);
  while (!opener_entered) {
    pthread_cond_wait(&disk_ready, &disk_mutex);
  }
  pthread_mutex_unlock(&disk_mutex);
  assert(record_end_at(2));
  record_write(input, 2, 0.25);
  assert(!record_main());
  pthread_mutex_lock(&disk_mutex);
  block_open = false;
  pthread_cond_signal(&disk_ready);
  pthread_mutex_unlock(&disk_mutex);
  assert(record_wait());
  char first_path[RECORD_PATH_CAP];
  memcpy(first_path, recorder.path, sizeof(first_path));
  assert(strncmp(first_path, "/tmp/ylc-recording-", strlen("/tmp/ylc-recording-")) == 0);
  read_take(first_path, LAYOUT, 2, main_expected);

  assert(record_node(&source));
  assert(record_end_at(2));
  audio_engine_render(&ctx, 2, ctx.spf);
  assert(record_wait());
  assert(strcmp(first_path, recorder.path) != 0);
  read_take(recorder.path, 3, 2, node_expected);
  assert(unlink(first_path) == 0);
  assert(unlink(recorder.path) == 0);
  // Wider nodes reuse the same pool, with fewer queued blocks.
  enum { WIDE_CHANNELS = MAX_INPUTS * 2 };
  double wide_samples[WIDE_CHANNELS];
  for (int ch = 0; ch < WIDE_CHANNELS; ch++) {
    wide_samples[ch] = 0.125;
  }
  Node wide = {.output = {.layout = WIDE_CHANNELS, .size = 1, .buf = wide_samples}};
  assert(record_node(&wide));
  assert(recorder.queue_slots == RECORD_QUEUE_BLOCKS / 2);
  assert(record_end_at(1));
  audio_engine_render(&ctx, 1, ctx.spf);
  assert(record_wait());
  read_take(recorder.path, WIDE_CHANNELS, 1, wide_samples);
  assert(unlink(recorder.path) == 0);
  assert(recorder.samples == capture_pool);
  assert(unlink(path) == 0);
  return 0;
}
