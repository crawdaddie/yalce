#include "./engine_core.h"
#include "../../lang/runtime/ylc_stdlib.h"
#include "./audio_loop.h"
#include "audio_profile.h"
#include "audio_clock.h"
#include "./scheduling.h"
#include "sf_buffer.h"
#include "record_history.h"
#include "render_split.h"
#include "render_workers.h"
#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <sndfile.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

enum { RECORD_QUEUE_BLOCKS = 64, RECORD_UNLIMITED = -1,
       RECORD_PATH_CAP = 128, RECORD_WAV_SUFFIX = 4,
       RECORD_POOL_SAMPLES = RECORD_QUEUE_BLOCKS * BUF_SIZE * MAX_INPUTS };
typedef enum { RECORD_NODE_SILENT, RECORD_NODE_LIVE } RecordNodeState;
typedef enum { RECORD_NOW, RECORD_PREPARED } RecordStart;
typedef enum { RECORD_NAMED, RECORD_TEMP } RecordFile;
static const uint64_t RECORD_NO_DEADLINE = UINT64_MAX;

typedef struct {
  SNDFILE *file;
  Node *node;
  double *samples;
  int channels;
  int sample_rate;
  RecordFile file_kind;
  char path[RECORD_PATH_CAP];
  int frames[RECORD_QUEUE_BLOCKS];
  int read_slot;
  int write_slot;
  int queued;
  int queue_slots;
  sf_count_t frames_left;
  atomic_uint_fast64_t start_tick;
  atomic_uint_fast64_t stop_tick;
  uint64_t captured_until;
  bool captured;
  bool stopping;
  bool failed;
  bool thread_started;
  atomic_bool active;
  atomic_bool worker_done;
  pthread_t thread;
  pthread_mutex_t mutex;
  pthread_mutex_t control;
  pthread_cond_t ready;
} AudioRecorder;

static AudioRecorder recorder = {
    .worker_done = true,
    .mutex = PTHREAD_MUTEX_INITIALIZER,
    .control = PTHREAD_MUTEX_INITIALIZER,
    .ready = PTHREAD_COND_INITIALIZER,
};
static _Atomic(Node *) recording_node;
static char *sf_path(_String path);

bool record_init(void) {
  pthread_mutex_lock(&recorder.control);
  if (recorder.samples) {
    pthread_mutex_unlock(&recorder.control);
    return true;
  }
  double *buffer = malloc((size_t)RECORD_POOL_SAMPLES * sizeof(double));
  if (!buffer) {
    fprintf(stderr, "record: cannot allocate capture buffer\n");
    pthread_mutex_unlock(&recorder.control);
    return false;
  }
  // Touch every page now, so the first take does not pay for lazy allocation.
  volatile double *touch = buffer;
  for (size_t i = 0; i < RECORD_POOL_SAMPLES; i++) {
    touch[i] = 0.;
  }
  if (atexit(record_stop) != 0) {
    free(buffer);
    pthread_mutex_unlock(&recorder.control);
    return false;
  }
  recorder.samples = buffer;
  pthread_mutex_unlock(&recorder.control);
  return true;
}

static Node *record_source(int frames) {
  if (!atomic_load(&recorder.active)) {
    return NULL;
  }
  uint64_t tick = get_current_sample();
  uint64_t start = atomic_load(&recorder.start_tick);
  uint64_t stop = atomic_load(&recorder.stop_tick);
  if (start == RECORD_NO_DEADLINE || tick >= stop ||
      (tick < start && start - tick >= (uint64_t)frames)) {
    return NULL;
  }
  return atomic_load(&recording_node);
}

static SNDFILE *record_temp_file(char *path) {
  struct timespec now;
  if (clock_gettime(CLOCK_REALTIME, &now) != 0) {
    return NULL;
  }
  int length = snprintf(path, RECORD_PATH_CAP,
      "/tmp/ylc-recording-%lld-%09ld-XXXXXX.wav", (long long)now.tv_sec, now.tv_nsec);
  if (length < 0 || length >= RECORD_PATH_CAP) {
    return NULL;
  }
  int fd = mkstemps(path, RECORD_WAV_SUFFIX);
  if (fd < 0) {
    fprintf(stderr, "record: cannot create temporary file: %s\n", strerror(errno));
    return NULL;
  }
  SF_INFO info = {.samplerate = recorder.sample_rate, .channels = recorder.channels,
                 .format = SF_FORMAT_RF64 | SF_FORMAT_FLOAT};
  SNDFILE *file = sf_open_fd(fd, SFM_WRITE, &info, SF_TRUE);
  if (!file) {
    fprintf(stderr, "record: cannot open temporary recording: %s\n", sf_strerror(NULL));
    close(fd);
    unlink(path);
  }
  return file;
}

static void *record_worker(void *unused) {
  if (recorder.file_kind == RECORD_TEMP) {
    // Audio can queue samples while this thread creates the file.
    char path[RECORD_PATH_CAP] = {0};
    SNDFILE *file = record_temp_file(path);
    pthread_mutex_lock(&recorder.mutex);
    if (!file) {
      recorder.failed = true;
      recorder.stopping = true;
      recorder.queued = 0;
      atomic_store(&recorder.active, false);
      atomic_store(&recording_node, NULL);
      atomic_store(&recorder.worker_done, true);
      pthread_mutex_unlock(&recorder.mutex);
      return NULL;
    }
    recorder.file = file;
    memcpy(recorder.path, path, sizeof(path));
    pthread_mutex_unlock(&recorder.mutex);
    fprintf(stderr, "record: %s\n", path);
  }
  pthread_mutex_lock(&recorder.mutex);
  for (;;) {
    while (!recorder.queued && !recorder.stopping) {
      pthread_cond_wait(&recorder.ready, &recorder.mutex);
    }
    if (!recorder.queued) {
      break;
    }

    int slot = recorder.read_slot;
    int frames = recorder.frames[slot];
    double *samples = recorder.samples +
        (size_t)slot * BUF_SIZE * recorder.channels;
    pthread_mutex_unlock(&recorder.mutex);

    // Keep this slot reserved while disk I/O runs outside the audio lock.
    sf_count_t written = sf_writef_double(recorder.file, samples, frames);
    pthread_mutex_lock(&recorder.mutex);
    recorder.read_slot = (slot + 1) % recorder.queue_slots;
    recorder.queued--;
    if (written != frames) {
      fprintf(stderr, "record: write failed: %s\n", sf_strerror(recorder.file));
      recorder.failed = true;
      recorder.stopping = true;
      recorder.queued = 0;
      atomic_store(&recorder.active, false);
    }
  }
  SNDFILE *file = recorder.file;
  pthread_mutex_unlock(&recorder.mutex);
  int result = sf_close(file);
  pthread_mutex_lock(&recorder.mutex);
  if (result) {
    fprintf(stderr, "record: close failed: %s\n", sf_error_number(result));
    recorder.failed = true;
  }
  recorder.file = NULL;
  atomic_store(&recorder.active, false);
  atomic_store(&recording_node, NULL);
  atomic_store(&recorder.worker_done, true);
  pthread_mutex_unlock(&recorder.mutex);
  return NULL;
}

static bool record_join(void) {
  if (recorder.thread_started) {
    pthread_join(recorder.thread, NULL);
    recorder.thread_started = false;
  }
  return !recorder.failed;
}

bool record_wait(void) {
  pthread_mutex_lock(&recorder.control);
  bool success = record_join();
  pthread_mutex_unlock(&recorder.control);
  return success;
}

bool record_finish(void) {
  pthread_mutex_lock(&recorder.control);
  pthread_mutex_lock(&recorder.mutex);
  atomic_store(&recorder.active, false);
  atomic_store(&recording_node, NULL);
  recorder.stopping = true;
  pthread_cond_signal(&recorder.ready);
  pthread_mutex_unlock(&recorder.mutex);
  bool success = record_join();
  pthread_mutex_unlock(&recorder.control);
  return success;
}

void record_stop(void) { (void)record_finish(); }

// Mark the private input tree before handing any part to the audio thread.
static void publish_node(Node *node) {
  if (!node || node->published) {
    return;
  }
  node->published = true;
  for (int i = 0; i < node->num_inputs && i < MAX_INPUTS; i++) {
    publish_node((Node *)node->connections[i].source_node_index);
  }
}

static int record_open(_String filename, double seconds, Node *node,
                         RecordStart start, RecordFile file_kind) {
  if ((file_kind == RECORD_NAMED &&
       (!filename.chars || filename.size <= 0 || filename.offset < 0 ||
        memchr(filename.chars + filename.offset, '\0', (size_t)filename.size))) ||
      !isfinite(seconds) || seconds < 0.) {
    return 0;
  }
  int sample_rate = ctx_sample_rate();
  int channels = node ? node->output.layout : LAYOUT;
  long double frame_limit = ceill((long double)seconds * sample_rate);
  if (sample_rate <= 0 || channels <= 0 || frame_limit > SF_COUNT_MAX ||
      (node && (!node->output.buf || node->output.size <= 0))) {
    return 0;
  }

  pthread_mutex_lock(&recorder.control);
  if (atomic_load(&recorder.active) || !atomic_load(&recorder.worker_done) ||
      !recorder.samples) {
    pthread_mutex_unlock(&recorder.control);
    return 0;
  }
  // Reap a completed finite take before reusing its storage.
  if (recorder.thread_started) {
    pthread_join(recorder.thread, NULL);
    recorder.thread_started = false;
  }

  SF_INFO info = {.samplerate = sample_rate, .channels = channels,
                 .format = (seconds == 0. ? SF_FORMAT_RF64 : SF_FORMAT_WAV) |
                           SF_FORMAT_FLOAT};
  if (!sf_format_check(&info)) {
    pthread_mutex_unlock(&recorder.control);
    return 0;
  }
  size_t slot_samples = (size_t)BUF_SIZE * channels;
  size_t slots = RECORD_POOL_SAMPLES / slot_samples;
  if (!slots) {
    pthread_mutex_unlock(&recorder.control);
    return 0;
  }
  if (slots > RECORD_QUEUE_BLOCKS) {
    slots = RECORD_QUEUE_BLOCKS;
  }
  char *path = file_kind == RECORD_NAMED ? sf_path(filename) : NULL;
  SNDFILE *file = recorder.samples && path ? sf_open(path, SFM_WRITE, &info) : NULL;
  free(path);
  if (!recorder.samples || (file_kind == RECORD_NAMED && !file)) {
    fprintf(stderr, "record: cannot open output: %s\n", sf_strerror(NULL));
    pthread_mutex_unlock(&recorder.control);
    return 0;
  }
  pthread_mutex_lock(&recorder.mutex);
  recorder.file = file;
  recorder.node = node;
  recorder.channels = channels;
  recorder.sample_rate = sample_rate;
  recorder.file_kind = file_kind;
  recorder.path[0] = '\0';
  recorder.read_slot = 0;
  recorder.write_slot = 0;
  recorder.queued = 0;
  recorder.queue_slots = (int)slots;
  recorder.frames_left = seconds == 0. ? RECORD_UNLIMITED : (sf_count_t)frame_limit;
  atomic_store(&recorder.start_tick,
               start == RECORD_PREPARED ? RECORD_NO_DEADLINE : get_current_sample());
  atomic_store(&recorder.stop_tick, RECORD_NO_DEADLINE);
  recorder.captured_until = 0;
  recorder.captured = false;
  recorder.stopping = false;
  recorder.failed = false;
  atomic_store(&recorder.worker_done, false);
  int result = pthread_create(&recorder.thread, NULL, record_worker, NULL);
  if (!result) {
    recorder.thread_started = true;
    publish_node(node);
    atomic_store(&recording_node, node);
    atomic_store(&recorder.active, true);
  }
  pthread_mutex_unlock(&recorder.mutex);
  if (result) {
    fprintf(stderr, "record: cannot start writer: %s\n", strerror(result));
    if (file) {
      sf_close(file);
    }
    recorder.file = NULL;
    atomic_store(&recorder.worker_done, true);
  }
  pthread_mutex_unlock(&recorder.control);
  return result == 0;
}

int record_start(_String filename, double seconds) {
  return record_init() && record_open(filename, seconds, NULL, RECORD_NOW, RECORD_NAMED);
}

bool record_node_start(_String filename, NodeRef node) {
  return node && record_init() && record_open(filename, 0., node, RECORD_NOW, RECORD_NAMED);
}

bool record_main(void) {
  return record_open((_String){0}, 0., NULL, RECORD_PREPARED, RECORD_TEMP) &&
         record_begin();
}

bool record_node(NodeRef node) {
  return node && record_open((_String){0}, 0., node, RECORD_PREPARED, RECORD_TEMP) &&
         record_begin();
}

_String record_path(void) {
  pthread_mutex_lock(&recorder.mutex);
  int32_t size = (int32_t)strlen(recorder.path);
  char *copy = ylc_string_alloc(size + 1);
  if (copy) {
    memcpy(copy, recorder.path, (size_t)size + 1);
  }
  pthread_mutex_unlock(&recorder.mutex);
  return (_String){.chars = copy, .size = copy ? size : 0};
}

static void record_halt(void) {
  recorder.stopping = true;
  atomic_store(&recorder.active, false);
  pthread_cond_signal(&recorder.ready);
}

bool record_begin_at(uint64_t tick) {
  tick = audio_event_tick(tick);
  pthread_mutex_lock(&recorder.mutex);
  if (!atomic_load(&recorder.active) ||
      atomic_load(&recorder.start_tick) != RECORD_NO_DEADLINE) {
    pthread_mutex_unlock(&recorder.mutex);
    return false;
  }
  if (tick < get_current_sample() || tick == RECORD_NO_DEADLINE) {
    fprintf(stderr, "record: missed start deadline\n");
    recorder.failed = true;
    record_halt();
    pthread_mutex_unlock(&recorder.mutex);
    return false;
  }
  atomic_store(&recorder.start_tick, tick);
  pthread_mutex_unlock(&recorder.mutex);
  return true;
}

bool record_end_at(uint64_t tick) {
  tick = audio_event_tick(tick);
  pthread_mutex_lock(&recorder.mutex);
  if (!atomic_load(&recorder.active)) {
    bool success = !recorder.failed;
    pthread_mutex_unlock(&recorder.mutex);
    return success;
  }
  if (recorder.captured && tick < recorder.captured_until) {
    fprintf(stderr, "record: missed stop deadline\n");
    recorder.failed = true;
    record_halt();
    pthread_mutex_unlock(&recorder.mutex);
    return false;
  }
  uint64_t stop = atomic_load(&recorder.stop_tick);
  if (tick < stop) {
    atomic_store(&recorder.stop_tick, tick);
  }
  if (tick <= atomic_load(&recorder.start_tick)) {
    record_halt();
  }
  pthread_mutex_unlock(&recorder.mutex);
  return true;
}

bool record_begin(void) { return record_begin_at(get_tl_tick()); }
bool record_end(void) { return record_end_at(get_tl_tick()); }

static void record_push(Node *source, const double *samples, int frames,
                         int available, double volume) {
  if (!atomic_load(&recorder.active) || frames <= 0 || frames > BUF_SIZE) {
    return;
  }
  pthread_mutex_lock(&recorder.mutex);
  if (!atomic_load(&recorder.active)) {
    pthread_mutex_unlock(&recorder.mutex);
    return;
  }
  uint64_t tick = get_current_sample();
  uint64_t start = atomic_load(&recorder.start_tick);
  uint64_t stop = atomic_load(&recorder.stop_tick);
  if (start == RECORD_NO_DEADLINE || (tick < start && start - tick >= (uint64_t)frames)) {
    pthread_mutex_unlock(&recorder.mutex);
    return;
  }
  if (tick >= stop) {
    record_halt();
    pthread_mutex_unlock(&recorder.mutex);
    return;
  }
  if (recorder.node != source) {
    pthread_mutex_unlock(&recorder.mutex);
    return;
  }
  if (!recorder.captured && tick > start) {
    fprintf(stderr, "record: missed first capture block\n");
    recorder.failed = true;
    record_halt();
    pthread_mutex_unlock(&recorder.mutex);
    return;
  }
  if (recorder.queued == recorder.queue_slots ||
      (source && source->output.layout != recorder.channels)) {
    fprintf(stderr, "record: capture overflow or channel layout changed\n");
    recorder.failed = true;
    recorder.stopping = true;
    atomic_store(&recorder.active, false);
    pthread_cond_signal(&recorder.ready);
    pthread_mutex_unlock(&recorder.mutex);
    return;
  }

  int first = tick < start ? (int)(start - tick) : 0;
  int last = stop - tick < (uint64_t)frames ? (int)(stop - tick) : frames;
  int count = last - first;
  if (recorder.frames_left != RECORD_UNLIMITED && count > recorder.frames_left) {
    count = (int)recorder.frames_left;
  }
  double *out = recorder.samples +
      (size_t)recorder.write_slot * BUF_SIZE * recorder.channels;
  for (int frame = 0; frame < count; frame++) {
    for (int channel = 0; channel < recorder.channels; channel++) {
      size_t index = (size_t)frame * recorder.channels + channel;
      size_t input = (size_t)(first + frame) * recorder.channels + channel;
      out[index] = samples && first + frame < available ? samples[input] * volume : 0.;
    }
  }
  recorder.frames[recorder.write_slot] = count;
  recorder.write_slot = (recorder.write_slot + 1) % recorder.queue_slots;
  recorder.queued++;
  recorder.captured = true;
  recorder.captured_until = tick + first + count;
  if (recorder.captured_until >= stop) {
    record_halt();
  }
  if (recorder.frames_left != RECORD_UNLIMITED) {
    recorder.frames_left -= count;
    if (!recorder.frames_left) {
      recorder.stopping = true;
      atomic_store(&recorder.active, false);
    }
  }
  pthread_cond_signal(&recorder.ready);
  pthread_mutex_unlock(&recorder.mutex);
}

void record_write(const double *samples, int frames, double volume) {
  record_history_write(samples, frames, volume);
  if (samples) {
    record_push(NULL, samples, frames, frames, volume);
  }
}

static void record_node_write(Node *source, int frames, RecordNodeState state) {
  int available = state == RECORD_NODE_LIVE ? source->output.size : 0;
  record_push(source, source->output.buf, frames, available, 1.);
}

typedef enum {
  BINOP_ADD,
  BINOP_SUB,
  BINOP_MUL,
  BINOP_DIV,
  BINOP_MOD,
} BinOp;

typedef struct {
  BinOp op;
} BinOpState;

typedef struct {
  double phase;
  int shape;
} OscState;

typedef struct {
  double carrier_phase;
  double mod_phase;
} PmState;

static int clamp_frame_offset(int frame_offset, int frame_count) {
  if (frame_offset < 0) {
    return 0;
  }
  if (frame_offset > frame_count) {
    return frame_count;
  }
  return frame_offset;
}

static void zero_output(double *out, int nframes, int layout) {
  if (out && nframes > 0 && layout > 0) {
    memset(out, 0, (size_t)nframes * (size_t)layout * sizeof(double));
  }
}

static Node *node_alloc(int state_size, int layout, int size,
                        const char *meta) {
  if (layout <= 0) {
    layout = 1;
  }
  if (size <= 0) {
    size = BUF_SIZE;
  }

  size_t state_bytes = (size_t)((state_size + 7) & ~7);
  size_t buffer_bytes = (size_t)layout * (size_t)size * sizeof(double);
  Node *node = calloc(1, sizeof(Node) + state_bytes + buffer_bytes);
  if (!node) {
    return NULL;
  }

  node->state_size = (int)state_bytes;
  node->state_ptr = state_bytes ? (void *)((char *)node + sizeof(Node)) : NULL;
  node->output = (Signal){
      .layout = layout,
      .size = size,
      .buf = (double *)((char *)node + sizeof(Node) + state_bytes),
  };
  node->meta = (char *)meta;
  return node;
}

void audio_engine_mark_dirty(Ctx *ctx) {
  if (ctx) {
    ctx->graph.generation++;
  }
}

static int render_plan_reserve(AudioRenderPlan *plan, int needed) {
  if (needed <= plan->capacity) {
    return 1;
  }

  if (plan->fixed) {
    return 0;
  }

  int capacity = plan->capacity ? plan->capacity : 16;
  while (capacity < needed) {
    capacity *= 2;
  }

  AudioRenderOp *ops = realloc(plan->ops, sizeof(AudioRenderOp) * capacity);
  if (!ops) {
    return 0;
  }

  plan->ops = ops;
  plan->capacity = capacity;
  free(plan->index);
  plan->index = calloc((size_t)INDEX_SLOTS_PER_OP * capacity, sizeof(*plan->index));
  if (plan->index) {
    for (int i = 0; i < plan->len; i++) {
      *render_plan_slot(plan, ops[i].node) = i + 1;
    }
  }
  return 1;
}

static int render_plan_emit(AudioRenderPlan *plan, Node *node) {
  if (!node->block_perform && !node->frame_perform &&
      !node->write_to_output && !node->bus) {
    return 1;
  }

  if (!render_plan_reserve(plan, plan->len + 1)) {
    return 0;
  }

  AudioRenderOp *op = &plan->ops[plan->len++];
  memset(op, 0, sizeof(*op));
  op->node = node;
  if (plan->index) {
    *render_plan_slot(plan, node) = plan->len;
  }
  op->state = node_state(node);

  for (int i = 0; i < node->num_inputs && i < MAX_INPUTS; i++) {
    op->inputs[i] = (Node *)node->connections[i].source_node_index;
  }

  return 1;
}

// Keep the dependency walk off the callback stack. Bucket heads are one-based.
enum { PATH_BUCKETS = 1024 };

static Node *next_producer(RenderVisit *visit) {
  Node *node = visit->node;
  while (visit->input < node->num_inputs && visit->input < MAX_INPUTS) {
    Node *input = (Node *)node->connections[visit->input++].source_node_index;
    if (input) {
      return input;
    }
  }

  // Unlink ended sources before the mixer reads its list.
  while (*visit->mix_link) {
    Node *source = *visit->mix_link;
    if (!source->trig_end) {
      visit->mix_link = &source->mix_next;
      return source;
    }
    *visit->mix_link = source->mix_next;
    source->mix_next = NULL;
  }
  return NULL;
}

static bool render_plan_add_node(AudioRenderPlan *plan, Node *node, int *heads) {
  int depth = 0;
  while (node || depth) {
    if (node && !node->trig_end && render_plan_index(plan, node) < 0) {
      int *head = &heads[render_node_hash(node) % PATH_BUCKETS];
      for (int i = *head; i; i = plan->path[i - 1].previous) {
        if (plan->path[i - 1].node == node) {
          return false;
        }
      }

      if (depth == plan->path_capacity) {
        if (plan->fixed) {
          return false;
        }
        int capacity = depth ? depth * 2 : 16;
        RenderVisit *path = realloc(plan->path, sizeof(*path) * capacity);
        if (!path) {
          return false;
        }
        plan->path = path;
        plan->path_capacity = capacity;
      }
      plan->path[depth++] = (RenderVisit){
          .node = node, .mix_link = &node->mix_head, .previous = *head};
      *head = depth;
    }

    if (!depth) {
      break;
    }
    RenderVisit *visit = &plan->path[depth - 1];
    node = next_producer(visit);
    if (node) {
      continue;
    }
    heads[render_node_hash(visit->node) % PATH_BUCKETS] = visit->previous;
    depth--;
    if (!render_plan_emit(plan, visit->node)) {
      return false;
    }
  }
  return true;
}

static void trace_plan_dep(FILE *out, const AudioRenderPlan *plan,
                           const Node *source) {
  int index = render_plan_index(plan, source);
  if (index < 0) {
    fprintf(out, "%s (unplanned)", source->meta ? source->meta : "node");
    return;
  }

  fprintf(out, "#%d", index);
}

static void trace_render_plan(FILE *out, const AudioRenderPlan *plan,
                              unsigned generation, const Node *recorded) {
  fprintf(out, "[render plan] generation %u -> %u, %d ops, %d DSP stages%s\n",
          plan->built_generation, generation, plan->len, plan->stage_count,
          recorded != plan->record_source ? ", recorder source changed" : "");
  for (int i = 0; i < plan->len; i++) {
    const AudioRenderOp *op = &plan->ops[i];
    const Node *node = op->node;
    fprintf(out, "  #%d %s", i, node->meta ? node->meta : "node");
    for (int input = 0; input < node->num_inputs && input < MAX_INPUTS; input++) {
      if (op->inputs[input]) {
        fprintf(out, " in[%d]=", input);
        trace_plan_dep(out, plan, op->inputs[input]);
      }
    }
    for (const Node *source = node->mix_head; source; source = source->mix_next) {
      fputs(" mix=", out);
      trace_plan_dep(out, plan, source);
    }

    if (node->bus) {
      fputs(" bus->", out);
      trace_plan_dep(out, plan, node->bus);
    }
    if (node->write_to_output) {
      fputs(" ->main", out);
    }
    if (node == recorded) {
      fputs(" ->recorder", out);
    }

    fprintf(out, " dsp-stage=%d", op->dsp_stage);
    if (node->worker_safe) {
      fputs(" worker-safe", out);
    }
    if (op->worker_span > 1) {
      fprintf(out, " worker-batch=%d", op->worker_span);
    }
    if (op->worker_region > 1) {
      fprintf(out, " worker-region=%d", op->worker_region);
    }
    fputc('\n', out);
  }
}

static bool render_plan_build(Ctx *ctx, Node *recorded, int record_offset) {
  AudioRenderPlan *plan = &ctx->render_plan;
  plan->len = 0;
  if (plan->index) {
    memset(plan->index, 0, (size_t)INDEX_SLOTS_PER_OP * plan->capacity * sizeof(*plan->index));
  }

  int heads[PATH_BUCKETS] = {0};
  // Only the live graph owns its list. Offline renders borrow the same nodes.
  Node **link = &ctx->graph.head;
  Node *last = NULL;
  while (*link) {
    Node *node = *link;
    if (node->trig_end && ctx == get_audio_ctx()) {
      *link = node->next;
      node->next = NULL;
      if (ctx->graph.tail == node) {
        ctx->graph.tail = last;
      }
      continue;
    }
    last = node;
    link = &node->next;
    if (!render_plan_add_node(plan, node, heads)) {
      goto failed;
    }
  }

  if (recorded) {
    int private_start = plan->len;
    if (!render_plan_add_node(plan, recorded, heads)) {
      goto failed;
    }
    // Start newly rendered private nodes at the capture offset, too.
    for (int i = private_start; i < plan->len; i++) {
      if (plan->ops[i].node->frame_offset < record_offset) {
        plan->ops[i].node->frame_offset = record_offset;
      }
    }
  }
  RenderSplitMode split = ctx == get_audio_ctx() && render_workers_active()
                              ? RENDER_DEPENDENCIES : RENDER_STAGES;
  render_split_build(plan, split);
  if (plan->trace) {
    trace_render_plan(stderr, plan, ctx->graph.generation, recorded);
  }
  plan->record_source = recorded;
  plan->built_generation = ctx->graph.generation;
  return true;

failed:
  // Never run a partial plan or reuse stale pointers after a graph edit.
  plan->len = 0;
  plan->built_generation = ctx->graph.generation - 1;
  return false;
}

static void render_op_dsp(AudioRenderOp *op, int frame_count, double spf) {
  Node *node = op->node;
  op->render_offset = frame_count;
  if (!node || node->trig_end) {
    return;
  }

  int frame_offset = clamp_frame_offset(node->frame_offset, frame_count);
  if (frame_offset == frame_count) {
    node->frame_offset = 0;
    return;
  }

  if (node->block_perform) {
    node->block_perform(node, op->state, op->inputs, frame_offset, frame_count, spf);
  } else if (node->frame_perform) {
    for (int frame = frame_offset; frame < frame_count; frame++) {
      node->frame_perform(node, op->state, op->inputs, frame, spf);
    }
  }
  op->render_offset = frame_offset;
}

static void render_op_mix(Ctx *ctx, AudioRenderOp *op, int frame_count) {
  int frame_offset = op->render_offset;
  int rendered_frames = frame_count - frame_offset;
  if (rendered_frames <= 0) {
    return;
  }

  Node *node = op->node;
  if (node->bus) {
    write_to_dac(node->bus->output.layout,
                 node->bus->output.buf +
                     ((size_t)frame_offset * node->bus->output.layout),
                 node->output.layout,
                 node->output.buf +
                     ((size_t)frame_offset * node->output.layout),
                 1, rendered_frames);
  }

  if (node->write_to_output) {
    write_to_dac(
        LAYOUT, ctx->output_buf + ((size_t)frame_offset * (size_t)LAYOUT),
        node->output.layout,
        node->output.buf + ((size_t)frame_offset * node->output.layout), 1,
        rendered_frames);
  }

  node->frame_offset = 0;
}

typedef struct {
  AudioRenderOp *ops;
  int frames;
  double spf;
} RenderBatch;

static void render_batch_op(void *data, int index) {
  RenderBatch *batch = data;
  render_op_dsp(&batch->ops[index], batch->frames, batch->spf);
}

static void profile_batch_op(void *data, int index) {
  double start = audio_profile_now();
  render_batch_op(data, index);
  audio_profile_add(PROFILE_DSP, start);
}

enum { SERIAL_OP_FRAMES = 1024, COST_TRIALS = 3 };
static const double MIN_TRIAL_SECONDS = 20e-6;
static const double PARALLEL_COST_LIMIT = 0.9;

// Compare real blocks once per stable small region. Never replay stateful DSP.
static bool prefer_workers(const DispatchCost *cost) {
  if (cost->trials < COST_TRIALS || cost->serial < MIN_TRIAL_SECONDS) {
    return false;
  }
  return cost->trials < 2 * COST_TRIALS ||
         cost->parallel < PARALLEL_COST_LIMIT * cost->serial;
}

static void render_plan_execute(Ctx *ctx, int frame_count, double spf) {
  AudioRenderPlan *plan = &ctx->render_plan;
  bool ended = false;
  bool use_workers = ctx == get_audio_ctx() && render_workers_active();
  bool profile = audio_profile_now() != 0.;
  void (*perform)(void *, int) = profile ? profile_batch_op : render_batch_op;

  for (int i = 0; i < plan->len;) {
    AudioRenderOp *op = &plan->ops[i];
    int region = op->worker_region;
    int count = region > 1 ? region : op->worker_span;
    RenderBatch batch = {op, frame_count, spf};
    bool dispatch = use_workers && count > 1;
    double trial = 0.;
    DispatchCost *cost = &op->cost;
    if (dispatch && (uint64_t)count * frame_count <= SERIAL_OP_FRAMES) {
      if (cost->frames != frame_count) {
        *cost = (DispatchCost){.frames = frame_count};
      }
      dispatch = prefer_workers(cost);
      if (cost->trials < COST_TRIALS ||
          (dispatch && cost->trials < 2 * COST_TRIALS)) {
        trial = audio_clock_now();
      }
      if (!dispatch && profile) {
        audio_profile_skip();
      }
    }

    bool parallel = dispatch && (region > 1
        ? render_workers_graph(plan, i, count, perform, &batch)
        : render_workers_run(count, perform, &batch));
    if (!parallel) {
      if (!use_workers || count < 2) {
        count = 1;
      }
      for (int j = 0; j < count; j++) {
        perform(&batch, j);
      }
    }
    if (trial > 0. && dispatch == parallel) {
      double elapsed = audio_clock_now() - trial;
      double *best = parallel ? &cost->parallel : &cost->serial;
      if (elapsed > 0.) {
        if (!*best || elapsed < *best) {
          *best = elapsed;
        }
        cost->trials++;
      }
    }

    double start = profile ? audio_profile_now() : 0.;
    for (int j = 0; j < count; j++) {
      render_op_mix(ctx, &op[j], frame_count);
      ended |= op[j].node->trig_end;
    }
    if (profile) {
      audio_profile_add(PROFILE_MIX, start);
    }
    i += count;
  }
  // Invalidate once after every worker has published its final samples.
  if (ended) {
    audio_engine_mark_dirty(ctx);
  }
}

void write_to_dac(int dac_layout, double *dac_buf, int layout, double *buf,
                  int output_num, int nframes) {
  if (!dac_buf || !buf || dac_layout <= 0 || layout <= 0 || nframes <= 0) {
    return;
  }

  // Keep source order fixed while letting the compiler vectorize across frames.
  if (output_num > 0 && dac_layout == 2 && layout == 1) {
    for (int i = 0; i < nframes; i++) {
      dac_buf[0] += buf[i];
      dac_buf[1] += buf[i];
      dac_buf += 2;
    }
    return;
  }
  if (output_num > 0 && layout == dac_layout) {
    size_t samples = (size_t)nframes * layout;
    for (size_t i = 0; i < samples; i++) {
      dac_buf[i] += buf[i];
    }
    return;
  }

  while (nframes--) {
    for (int c = 0; c < dac_layout; c++) {
      double sample = buf[c < layout ? c : 0];
      if (output_num > 0) {
        dac_buf[c] += sample;
      } else {
        dac_buf[c] = sample;
      }
    }
    buf += layout;
    dac_buf += dac_layout;
  }
}

double ylc_read_inlet_node(void *node_raw, int64_t frame) {
  return ylc_read_inlet_node_lane_i32(node_raw, (int)frame, 0);
}

double ylc_read_inlet_node_lane_i32(void *node_raw, int frame, int lane) {
  return node_read_lane(node_raw, frame, lane);
}

static const ylc_node_allocator_t *ylc_current_node_allocator = NULL;

const ylc_node_allocator_t *ylc_node_allocator_get(void) {
  return ylc_current_node_allocator;
}

void ylc_node_allocator_set(const ylc_node_allocator_t *allocator) {
  ylc_current_node_allocator = allocator;
}

void audio_engine_render(Ctx *ctx, int frame_count, double spf) {
  if (!ctx || frame_count <= 0) {
    return;
  }

  double render_start = audio_profile_now();
  zero_output(ctx->output_buf, frame_count, LAYOUT);

  Node *recorded = ctx == get_audio_ctx() ? record_source(frame_count) : NULL;
  RecordNodeState record_state = recorded && !recorded->trig_end
      ? RECORD_NODE_LIVE : RECORD_NODE_SILENT;
  if (ctx->render_plan.built_generation != ctx->graph.generation ||
      ctx->render_plan.record_source != recorded) {
    uint64_t start = atomic_load(&recorder.start_tick);
    uint64_t tick = get_current_sample();
    int offset = recorded && start > tick ? (int)(start - tick) : 0;
    double rebuild_start = audio_profile_now();
    if (!render_plan_build(ctx, recorded, offset)) {
      audio_profile_reject();
      record_state = RECORD_NODE_SILENT;
    }
    audio_profile_add(PROFILE_REBUILD, rebuild_start);
  }

  render_plan_execute(ctx, frame_count, spf);
  if (recorded) {
    record_node_write(recorded, frame_count, record_state);
  }
  audio_profile_add(PROFILE_RENDER, render_start);
}

void user_ctx_callback(Ctx *ctx, uint64_t current_tick, int frame_count,
                       double spf) {
  ctx->output_buf_frames = frame_count;
  process_audio_events_pre(current_tick, frame_count, &ctx->msg_queue);
  audio_engine_render(ctx, frame_count, spf);
  ctx_main_scope_publish(ctx, frame_count);
  process_audio_events_post();
}

void node_connect_input(int idx, NodeRef node, NodeRef input) {
  if (!node || idx < 0 || idx >= MAX_INPUTS) {
    return;
  }
  node->connections[idx].input_index = idx;
  node->connections[idx].source_node_index = (uint64_t)input;
  if (idx >= node->num_inputs) {
    __atomic_store_n(&node->num_inputs, idx + 1, __ATOMIC_RELAXED);
  }
}

void plug_input_in_graph(int idx, NodeRef node, NodeRef input) {
  if (!node || idx < 0 || idx >= MAX_INPUTS) {
    return;
  }
  if (node->published) {
    set_input_buf(idx, input, node);
    return;
  }
  node_connect_input(idx, node, input);
}

NodeRef const_sig(double value) {
  Node *node = node_alloc(0, 1, BUF_SIZE, "const");
  if (!node) {
    return NULL;
  }
  for (int i = 0; i < BUF_SIZE; i++) {
    node->output.buf[i] = value;
  }
  return node;
}

NodeRef play_node_offset(uint64_t tick, NodeRef node) {
  if (!node) {
    return NULL;
  }
  if (init_audio() != 0) {
    return NULL;
  }
  publish_node(node);
  push_msg(&ctx.msg_queue,
           (audio_instruction){NODE_ADD, tick, {.NODE_ADD = {.target = node}}});
  return node;
}

NodeRef play_node(NodeRef node) {
  return play_node_offset(get_tl_tick(), node);
}

NodeRef play_node_before(NodeRef target, NodeRef node) {
  if (init_audio() != 0) {
    return NULL;
  }
  publish_node(node);
  push_msg(&ctx.msg_queue,
           (audio_instruction){
               NODE_ADD_BEFORE,
               get_tl_tick(),
               {.NODE_ADD_BEFORE = {.target = target, .node = node}}});
  return node;
}

typedef struct {
  NodeRef target;
  int gate_input;
} ClosePayload;

static void close_gate(ClosePayload *payload, uint64_t tick) {
  push_msg(
      &ctx.msg_queue,
      (audio_instruction){NODE_SET_SCALAR,
                          tick,
                          {.NODE_SET_SCALAR = {.target = payload->target,
                                               .input = payload->gate_input,
                                               .value = 0.0}}});
  free(payload);
}

NodeRef play_node_dur(uint64_t tick, double dur, int gate_in, NodeRef node) {
  play_node_offset(tick, node);
  ClosePayload *payload = malloc(sizeof(ClosePayload));
  if (payload) {
    *payload = (ClosePayload){.target = node, .gate_input = gate_in};
    schedule_event(tick, dur, (SchedulerCallback)close_gate, payload);
  }
  return node;
}

NodeRef play_node_offset_w_kill(uint64_t tick, double dur, int gate_in,
                                NodeRef node) {
  return play_node_dur(tick, dur, gate_in, node);
}

NodeRef set_input_scalar_offset(NodeRef node, int input, uint64_t tick,
                                double value) {
  push_msg(&ctx.msg_queue,
           (audio_instruction){NODE_SET_SCALAR,
                               tick,
                               {.NODE_SET_SCALAR = {.target = node,
                                                    .input = input,
                                                    .value = value}}});
  return node;
}

NodeRef set_input_scalar(NodeRef node, int input, double value) {
  return set_input_scalar_offset(node, input, get_tl_tick(), value);
}

NodeRef set_input_trig_offset(NodeRef node, int input, uint64_t tick) {
  push_msg(
      &ctx.msg_queue,
      (audio_instruction){NODE_SET_TRIG,
                          tick,
                          {.NODE_SET_TRIG = {.target = node, .input = input}}});
  return node;
}

NodeRef set_input_trig(NodeRef node, int input) {
  return set_input_trig_offset(node, input, get_tl_tick());
}

void bind_buf(NodeRef node, int param, int state_offset, void *buffer) {
  if (!node || param < 0 || param >= MAX_INPUTS || state_offset < 0 ||
      state_offset + (int)sizeof(void *) > node->state_size) {
    return;
  }

  node->buffer_param_mask |= UINT64_C(1) << param;
  node->buffer_offsets[param] = state_offset;
  void **slot = node_buf_slot(node, param);
  if (slot) {
    *slot = buffer;
  }
}

NodeRef set_buf(NodeRef node, int param, void *buffer) {
  push_msg(&ctx.msg_queue,
           (audio_instruction){NODE_SET_BUFFER,
                               get_tl_tick(),
                               {.NODE_SET_BUFFER = {.target = node,
                                                    .param = param,
                                                    .value = buffer}}});
  return node;
}

NodeRef set_input_buf(int input, NodeRef buf, NodeRef node) {
  publish_node(node);
  publish_node(buf);
  push_msg(
      &ctx.msg_queue,
      (audio_instruction){
          NODE_SET_INPUT,
          get_tl_tick(),
          {.NODE_SET_INPUT = {.target = node, .input = input, .value = buf}}});
  return node;
}

NodeRef set_input_buf_immediate(int input, NodeRef buf, NodeRef node) {
  plug_input_in_graph(input, node, buf);
  return node;
}

NodeRef pipe_into(NodeRef filter, int idx, NodeRef node) {
  if (!filter || !node || idx < 0 || idx >= MAX_INPUTS) {
    return filter;
  }
  if (filter->published || node->published) {
    publish_node(filter);
    publish_node(node);
    push_msg(&ctx.msg_queue, (audio_instruction){
        NODE_PIPE_INPUT, get_tl_tick(), {.NODE_PIPE_INPUT = {filter, idx, node}}});
    return filter;
  }
  node_connect_input(idx, filter, node);
  node->write_to_output = false;
  return filter;
}

/* Per-frame mix-bus perform. Mono sources broadcast to every bus lane; extra
   source lanes are ignored. Sources whose trig_end has been set are skipped. */
static void mix_bus_perform(void *node_raw, void *state, void *inputs,
                            int frame, double spf) {
  (void)state;
  (void)inputs;
  (void)spf;
  Node *node = (Node *)node_raw;
  if (!node || !node->output.buf || frame < 0 || frame >= node->output.size) {
    return;
  }

  int bus_layout = node->output.layout > 0 ? node->output.layout : 1;
  for (int channel = 0; channel < bus_layout; channel++) {
    double sample = 0.0;
    for (Node *source = node->mix_head; source; source = source->mix_next) {
      if (source->trig_end || !source->output.buf ||
          frame >= source->output.size) {
        continue;
      }

      int source_layout = source->output.layout > 0 ? source->output.layout : 1;
      int source_channel = channel < source_layout ? channel : 0;
      sample += source->output.buf[(size_t)frame * (size_t)source_layout +
                                   (size_t)source_channel];
    }

    node->output.buf[(size_t)frame * (size_t)bus_layout + (size_t)channel] =
        sample;
  }
}

/* Return the mix bus feeding `target`'s input slot, creating and connecting
   one on first use. The bus replaces the target's existing input connection
   and becomes the persistent summing point for every play_into voice.

   The target output layout is the best available layout proxy. The robust
   fix is per-input layout metadata populated by audio-node construction. */
static Node *play_into_mix_bus(NodeRef target, int input, NodeRef source) {
  if (input < 0 || input >= MAX_INPUTS ||
      __atomic_load_n(&target->num_inputs, __ATOMIC_RELAXED) <= 0) {
    return NULL;
  }

  // Multiple voices can arrive before the first bus installation is consumed.
  if (!target->mix_buses) {
    target->mix_buses = calloc(MAX_INPUTS, sizeof(Node *));
    if (!target->mix_buses) {
      return NULL;
    }
  }
  Node *bus = target->mix_buses[input];
  if (bus) {
    return bus;
  }

  int layout = __atomic_load_n(&target->output.layout, __ATOMIC_RELAXED);
  if (layout <= 1) {
    layout = __atomic_load_n(&source->output.layout, __ATOMIC_RELAXED);
  }

  bus = node_alloc(0, layout, BUF_SIZE, "mix_bus");
  if (!bus) {
    return NULL;
  }
  bus->frame_perform = mix_bus_perform;
  bus->worker_safe = true;

  target->mix_buses[input] = bus;
  return bus;
}

static NodeRef play_into_common(uint64_t tick, NodeRef target, int input,
                                NodeRef node) {
  if (!target || !node) {
    return node;
  }
  if (init_audio() != 0) {
    return NULL;
  }

  Node *bus = play_into_mix_bus(target, input, node);
  if (!bus) {
    return node;
  }

  publish_node(target);
  publish_node(node);
  /* Route the voice through the msg queue: the audio thread adds it to the
     bus's source list at the block boundary, coherent with play_node
     timing. The voice is not written to the main output. */
  push_msg(
      &ctx.msg_queue,
      (audio_instruction){NODE_MIX_INPUT,
                          tick,
                          {.NODE_MIX_INPUT = {target, input, bus, node}}});
  return node;
}

NodeRef play_into_offset(uint64_t tick, NodeRef target, NodeRef node) {
  if (!target || !node) {
    return node;
  }
  int inputs = __atomic_load_n(&target->num_inputs, __ATOMIC_RELAXED);
  return play_into_common(tick, target, inputs - 1, node);
}

NodeRef play_into(NodeRef target, NodeRef node) {
  return play_into_offset(get_tl_tick(), target, node);
}

NodeRef play_into_idx(NodeRef target, int idx, NodeRef node) {
  return play_into_common(get_tl_tick(), target, idx, node);
}

double midi_to_freq(int midi_note) {
  return 440.0 * pow(2.0, ((double)midi_note - 69.0) / 12.0);
}

double dmidi_to_freq(double midi_note) {
  return 440.0 * pow(2.0, (midi_note - 69.0) / 12.0);
}

double semi_to_ratio(int semitones) {
  return pow(2.0, (double)semitones / 12.0);
}

SignalRef node_out(NodeRef node) { return node ? &node->output : NULL; }

double *sig_raw(SignalRef sig) { return sig ? sig->buf : NULL; }

int sig_size(SignalRef sig) { return sig ? sig->size : 0; }

int sig_layout(SignalRef sig) { return sig ? sig->layout : 0; }

NodeRef array_to_buf(struct arr a) {
  Node *node = node_alloc(0, 1, a.size, "array_buf");
  if (!node) {
    return NULL;
  }
  node->output.buf = a.data;
  return node;
}

NodeRef inlet(double default_val) { return const_sig(default_val); }

NodeRef multi_chan_inlet(int layout, double default_val) {
  Node *node = node_alloc(0, layout, BUF_SIZE, "inlet");
  if (!node) {
    return NULL;
  }
  for (int i = 0; i < layout * BUF_SIZE; i++) {
    node->output.buf[i] = default_val;
  }
  return node;
}

NodeRef hw_inlet(int idx) {
  Signal *signal = request_hw_input(idx);
  if (!signal) {
    return NULL;
  }

  Node *node = node_alloc(0, 1, BUF_SIZE, "hw_inlet");
  if (!node) {
    return NULL;
  }
  node->output = *signal;
  return node;
}

NodeRef buf_ref(NodeRef buf) {
  if (!buf) {
    return NULL;
  }
  Node *node = node_alloc(0, buf->output.layout, buf->output.size, "buf_ref");
  if (!node) {
    return NULL;
  }
  node->output = buf->output;
  return node;
}

NodeRef render_to_buf(int frames, NodeRef node) {
  if (!node || frames <= 0) {
    return NULL;
  }

  Node *out = node_alloc(0, node->output.layout, frames, "render_buf");
  if (!out) {
    return NULL;
  }

  int rendered = 0;
  int old_write = node->write_to_output;
  node->write_to_output = true;
  Ctx render_ctx = *get_audio_ctx();
  double dac[BUF_SIZE * LAYOUT];
  render_ctx.output_buf = dac;
  render_ctx.graph = (node_group_state){
      .head = node,
      .tail = node,
      .generation = 1,
  };
  render_ctx.render_plan = (AudioRenderPlan){0};

  while (rendered < frames) {
    int nframes = frames - rendered;
    if (nframes > BUF_SIZE) {
      nframes = BUF_SIZE;
    }
    audio_engine_render(&render_ctx, nframes, ctx.spf);
    write_to_dac(node->output.layout,
                 out->output.buf +
                     ((size_t)rendered * (size_t)node->output.layout),
                 node->output.layout, node->output.buf, 0, nframes);
    rendered += nframes;
  }
  render_plan_free(&render_ctx.render_plan);
  node->write_to_output = old_write;
  return out;
}

void node_replace(NodeRef a, NodeRef b) {
  if (!a || !b) {
    return;
  }
  if (a->published || b->published) {
    publish_node(a);
    publish_node(b);
    push_msg(&ctx.msg_queue, (audio_instruction){
        NODE_REPLACE, get_tl_tick(), {.NODE_REPLACE = {a, b}}});
    return;
  }
  node_swap_dsp(a, b);
}

NodeRef null_synth_node(void) { return NULL; }

NodeRef chain(NodeRef tail) { return tail; }

int _read_file(const char *filename, Signal *signal, int *sf_sample_rate) {

  SNDFILE *infile;
  SF_INFO sfinfo;
  int readcount;
  memset(&sfinfo, 0, sizeof(sfinfo));

  if (*filename == '~') {
    char *HOME = getenv("HOME");
    if (!HOME) {
      fprintf(stderr, "could not resolve ~");
      return 1;
    }

    char *mem = calloc(strlen(HOME) + strlen(filename), sizeof(char));
    sprintf(mem, "%s%s", HOME, filename + 1);
    filename = mem;
  }

  if (!(infile =
            sf_open(filename, SFM_READ,
                    &sfinfo))) { /* Open failed so print an error message. */
    printf("Not able to open input file %s.\n", filename);
    /* Print the error message from libsndfile. */
    puts(sf_strerror(NULL));
    return 1;
  };

  if (sfinfo.channels > MAX_SF_CHANNELS) {
    printf("Not able to process more than %d channels\n", MAX_SF_CHANNELS);
    sf_close(infile);
    return 1;
  };

  size_t total_size = sfinfo.channels * sfinfo.frames;

  double *buf = calloc((int)total_size, sizeof(double));
  // double *buf = signal->buf;

  // reads channels in interleaved
  int read = sf_read_double(infile, buf, total_size);
  if (read != total_size) {
    printf("warning read failure, read %d != total size) %zu", read,
           total_size);
  }

  sf_close(infile);
  signal->size = sfinfo.frames;
  signal->layout = sfinfo.channels;
  signal->buf = buf;
  *sf_sample_rate = sfinfo.samplerate;
  fprintf(stderr,
          "read %d frames from '%s' buf %p [channels: %d samplerate: %d]\n",
          read, filename, buf, sfinfo.channels, sfinfo.samplerate);
  return 0;
};

// {	sf_count_t	frames ;
// 	int			samplerate ;
// 	int			channels ;
// 	int			format ;
// 	int			sections ;
// 	int			seekable ;
// } ;

typedef struct _SF_Open_Payload {
  SNDFILE *fd;
  uint64_t frames;
  int32_t samplerate;
  int32_t channels;
} _SF_Open_Payload;

typedef struct _SF_Open_Opt {
  char status;
  _SF_Open_Payload payload;
} _SF_Open_Opt;

typedef struct {
  YlcRcHeader rc;
  double data[];
} SfArrayPayload;

typedef struct SfBuffer {
  SfBufferView view;
  SfArrayPayload *array;
  int index;
  int frames;
  int channels;
  int samplerate;
  struct SfBuffer *next;
} SfBuffer;

_Static_assert(offsetof(SfBuffer, view) == 0, "sf_buffer_view requires a prefix");

static SfBuffer *sf_buffers;
static int sf_buffer_next;

static char *sf_path(_String path) {
  if (!path.chars || path.size <= 0) {
    return NULL;
  }

  if (path.chars[path.offset] != '~') {
    return strndup(path.chars + path.offset, (size_t)path.size);
  }

  const char *home = getenv("HOME");
  if (!home) {
    return NULL;
  }

  size_t suffix_size = (size_t)path.size - 1;
  size_t home_size = strlen(home);
  char *result = malloc(home_size + suffix_size + 1);
  if (!result) {
    return NULL;
  }

  memcpy(result, home, home_size);
  memcpy(result + home_size, path.chars + path.offset + 1, suffix_size);
  result[home_size + suffix_size] = '\0';
  return result;
}

int load_sf_buffer(_String path) {
  char *filename = sf_path(path);
  if (!filename) {
    return -1;
  }

  SF_INFO info = {0};
  SNDFILE *file = sf_open(filename, SFM_READ, &info);
  free(filename);
  if (!file || info.frames <= 0 || info.channels <= 0) {
    if (file) {
      sf_close(file);
    }
    return -1;
  }

  uint64_t samples = (uint64_t)info.frames * (uint64_t)info.channels;
  if (samples > SIZE_MAX / sizeof(double) || samples > INT32_MAX) {
    sf_close(file);
    return -1;
  }

  size_t bytes = sizeof(SfArrayPayload) + (size_t)samples * sizeof(double);
  SfArrayPayload *array = malloc(bytes);
  SfBuffer *buffer = malloc(sizeof(*buffer));
  if (!array || !buffer) {
    free(array);
    free(buffer);
    sf_close(file);
    return -1;
  }

  array->rc.rc = 1;
  array->rc.tag_or_size_class = 0;
  sf_count_t read = sf_read_double(file, array->data, (sf_count_t)samples);
  sf_close(file);
  if (read != (sf_count_t)samples) {
    free(array);
    free(buffer);
    return -1;
  }

  *buffer = (SfBuffer){
      .view = {array->data, (int)info.frames, info.channels, info.samplerate},
      .array = array,
      .index = sf_buffer_next++,
      .frames = (int)info.frames,
      .channels = info.channels,
      .samplerate = info.samplerate,
      .next = sf_buffers,
  };
  sf_buffers = buffer;
  return buffer->index;
}

int load_sf_buffer_sel(_String path, double st, double end) {
  if (!isfinite(st) || !isfinite(end) || st < 0 || end <= st) {
    return -1;
  }

  char *filename = sf_path(path);
  if (!filename) {
    return -1;
  }

  SF_INFO info = {0};
  SNDFILE *file = sf_open(filename, SFM_READ, &info);
  free(filename);
  if (!file || info.frames <= 0 || info.channels <= 0 ||
      info.samplerate <= 0) {
    if (file) {
      sf_close(file);
    }
    return -1;
  }

  // Clamp before conversion so times beyond EOF cannot overflow frame counts.
  double start_pos = st * info.samplerate;
  double end_pos = end * info.samplerate;
  if (start_pos >= (double)info.frames) {
    sf_close(file);
    return -1;
  }

  sf_count_t start_frame = (sf_count_t)start_pos;
  sf_count_t end_frame = end_pos >= (double)info.frames
                             ? info.frames
                             : (sf_count_t)end_pos;
  sf_count_t frames = end_frame - start_frame;
  if (frames <= 0 || frames > INT32_MAX) {
    sf_close(file);
    return -1;
  }

  uint64_t samples = (uint64_t)frames * (uint64_t)info.channels;
  if (samples > (SIZE_MAX - sizeof(SfArrayPayload)) / sizeof(double) ||
      samples > INT32_MAX ||
      sf_seek(file, start_frame, SEEK_SET) != start_frame) {
    sf_close(file);
    return -1;
  }

  size_t bytes = sizeof(SfArrayPayload) + (size_t)samples * sizeof(double);
  SfArrayPayload *array = malloc(bytes);
  SfBuffer *buffer = malloc(sizeof(*buffer));
  if (!array || !buffer) {
    free(array);
    free(buffer);
    sf_close(file);
    return -1;
  }

  array->rc.rc = 1;
  array->rc.tag_or_size_class = 0;
  sf_count_t read = sf_readf_double(file, array->data, frames);
  sf_close(file);
  if (read != frames) {
    free(array);
    free(buffer);
    return -1;
  }

  *buffer = (SfBuffer){
      .view = {array->data, (int)frames, info.channels, info.samplerate},
      .array = array,
      .index = sf_buffer_next++,
      .frames = (int)frames,
      .channels = info.channels,
      .samplerate = info.samplerate,
      .next = sf_buffers,
  };
  sf_buffers = buffer;
  return buffer->index;
}

void *load_sf_buffer_path(_String path) {
  int index = load_sf_buffer(path);
  return index < 0 ? NULL : sf_buffer(index);
}

void *load_sf_buffer_path_sel(_String path, double st, double end) {
  int index = load_sf_buffer_sel(path, st, end);
  return index < 0 ? NULL : sf_buffer(index);
}

void *sf_buffer(int index) {
  if (index < 0) {
    return NULL;
  }

  SfBuffer *buffer = sf_buffers;
  while (buffer && buffer->index != index) {
    buffer = buffer->next;
  }
  return buffer;
}

/* References remain valid while the engine registry is alive. */
void *sf_ref_load(_String path) { return load_sf_buffer_path(path); }

void *sf_ref_load_sel(_String path, double st, double end) {
  return load_sf_buffer_path_sel(path, st, end);
}

bool sf_ref_valid(void *raw) {
  SfBuffer *buffer = raw;
  return buffer && buffer->channels > 0 && buffer->channels <= 2;
}

const SfBufferView *sf_ref_view(void *raw) {
  return sf_buffer_view(raw);
}

_DoubleArray sf_buffer_data(void *raw_buffer) {
  SfBuffer *buffer = raw_buffer;
  if (!buffer || !buffer->array) {
    return (_DoubleArray){0, 0, NULL};
  }

  __ylc_dup(buffer->array->data);
  return (_DoubleArray){
      .size = buffer->frames * buffer->channels,
      .offset = 0,
      .data = buffer->array->data,
  };
}

int sf_buffer_frames(void *raw_buffer) {
  SfBuffer *buffer = raw_buffer;
  return buffer ? buffer->frames : 0;
}

int sf_buffer_channels(void *raw_buffer) {
  SfBuffer *buffer = raw_buffer;
  return buffer ? buffer->channels : 0;
}

int sf_buffer_samplerate(void *raw_buffer) {
  SfBuffer *buffer = raw_buffer;
  return buffer ? buffer->samplerate : 0;
}

_Static_assert(sizeof(_SF_Open_Payload) == 24,
               "SFInfo payload ABI must match YLC tuple payload size");
_Static_assert(offsetof(_SF_Open_Opt, payload) == 8,
               "Option payload must be aligned after the tag");
_Static_assert(
    sizeof(_SF_Open_Opt) == 32,
    "Option of SFInfo ABI must match { i8, { ptr, i64, i32, i32 } }");

static _String ylc_string_from_c_abi(uint64_t size_offset, const char *chars) {
  return (_String){
      .size = (int32_t)(size_offset & UINT32_C(0xffffffff)),
      .offset = (int32_t)(size_offset >> 32),
      .chars = chars,
  };
}

static _SF_Open_Opt sf_open_none(void) {
  return (_SF_Open_Opt){.status = 1, .payload = {0}};
}

static _SF_Open_Opt sf_open_some(SNDFILE *infile, const SF_INFO *sfinfo) {
  return (_SF_Open_Opt){
      .status = 0,
      .payload =
          {
              .fd = infile,
              .frames = (uint64_t)sfinfo->frames,
              .samplerate = sfinfo->samplerate,
              .channels = sfinfo->channels,
          },
  };
}

_SF_Open_Opt sf_open_opt(uint64_t path_size_offset, const char *path_chars) {
  _String path = ylc_string_from_c_abi(path_size_offset, path_chars);
  const char *filename = path.chars;

  SF_INFO sfinfo;
  SNDFILE *infile;
  char *full_path = NULL;

  if (!filename || path.size <= 0) {
    fprintf(stderr, "empty soundfile path\n");
    return sf_open_none();
  }

  if (*filename == '~') {
    char *HOME = getenv("HOME");
    if (!HOME) {
      fprintf(stderr, "could not resolve ~");
      return sf_open_none();
    }

    full_path = calloc(strlen(HOME) + strlen(filename), sizeof(char));
    if (!full_path) {
      return sf_open_none();
    }
    sprintf(full_path, "%s%s", HOME, filename + 1);
    filename = full_path;
  }

  if (!(infile =
            sf_open(filename, SFM_READ,
                    &sfinfo))) { /* Open failed so print an error message. */
    printf("Not able to open input file %s.\n", filename);
    /* Print the error message from libsndfile. */
    puts(sf_strerror(NULL));
    if (full_path) {
      free(full_path);
    }
    return sf_open_none();
  };

  if (full_path) {
    free(full_path);
  }
  return sf_open_some(infile, &sfinfo);
}
//
// NodeRef load_soundfile(_String path) {
//   Node *sf = malloc(sizeof(Node) + sizeof(sf_meta));
//   sf_meta *meta = (sf_meta *)((Node *)sf + 1);
//   if (_read_file(path.chars, &sf->output, &meta->sample_rate) != 0) {
//     return NULL;
//   }
//   // printf("created sf node %d %d (%d)\n", sf->output.layout,
//   sf->output.size,
//   // meta->sample_rate);
//
//   return sf;
// }

NodeRef load_soundfile(_String filename) {
  printf("load sf %s\n", filename.chars);
  return NULL;
}
