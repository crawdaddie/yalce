#include "./engine_core.h"
#include "../lang/runtime/ylc_stdlib.h"
#include "./audio_loop.h"
#include "./scheduling.h"
#include "sf_buffer.h"
#include <math.h>
#include <pthread.h>
#include <sndfile.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
  SNDFILE *file;
  sf_count_t frames_left;
  double samples[BUF_SIZE * LAYOUT];
  pthread_mutex_t mutex;
} AudioRecorder;

static AudioRecorder recorder = {
    .file = NULL,
    .frames_left = 0,
    .mutex = PTHREAD_MUTEX_INITIALIZER,
};

int record_start(_String filename, double seconds) {
  if (!filename.chars || filename.chars[0] == '\0' || seconds <= 0.0) {
    return 0;
  }

  int sample_rate = ctx_sample_rate();
  if (sample_rate <= 0) {
    return 0;
  }

  SF_INFO info = {0};
  info.samplerate = sample_rate;
  info.channels = LAYOUT;
  info.format = SF_FORMAT_WAV | SF_FORMAT_FLOAT;

  fprintf(stderr, "record: opening `%s`\n", filename.chars);
  SNDFILE *file = sf_open(filename.chars, SFM_WRITE, &info);
  fprintf(stderr, "record: sf_open returned %p\n", (void *)file);
  if (!file) {
    fprintf(stderr, "record_start: %s\n", sf_strerror(NULL));
    return 0;
  }

  sf_count_t frames = (sf_count_t)ceil(seconds * (double)sample_rate);

  pthread_mutex_lock(&recorder.mutex);
  if (recorder.file) {
    sf_close(recorder.file);
  }
  recorder.file = file;
  recorder.frames_left = frames;
  pthread_mutex_unlock(&recorder.mutex);

  return 1;
}

void record_stop(void) {
  pthread_mutex_lock(&recorder.mutex);
  if (recorder.file) {
    sf_close(recorder.file);
    recorder.file = NULL;
  }
  recorder.frames_left = 0;
  pthread_mutex_unlock(&recorder.mutex);
}

void record_write(const double *samples, int frames, double volume) {
  if (!samples || frames <= 0 || frames > BUF_SIZE) {
    return;
  }

  pthread_mutex_lock(&recorder.mutex);
  if (!recorder.file || recorder.frames_left <= 0) {
    pthread_mutex_unlock(&recorder.mutex);
    return;
  }

  sf_count_t write_frames = frames;
  if (write_frames > recorder.frames_left) {
    write_frames = recorder.frames_left;
  }

  for (sf_count_t i = 0; i < write_frames * LAYOUT; i++) {
    recorder.samples[i] = samples[i] * volume;
  }

  sf_count_t written =
      sf_writef_double(recorder.file, recorder.samples, write_frames);
  if (written != write_frames) {
    fprintf(stderr, "record_write: %s\n", sf_strerror(recorder.file));
    sf_close(recorder.file);
    recorder.file = NULL;
    recorder.frames_left = 0;
    pthread_mutex_unlock(&recorder.mutex);
    return;
  }

  recorder.frames_left -= written;
  if (recorder.frames_left == 0) {
    sf_close(recorder.file);
    recorder.file = NULL;
  }
  pthread_mutex_unlock(&recorder.mutex);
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

static void *node_state(Node *node) {
  if (!node) {
    return NULL;
  }
  return node->state_ptr ? node->state_ptr : (void *)(node + 1);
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
  return 1;
}

static int render_plan_contains(AudioRenderPlan *plan, Node *node) {
  for (int i = 0; i < plan->len; i++) {
    if (plan->ops[i].node == node) {
      return 1;
    }
  }
  return 0;
}

static int render_plan_add_node(AudioRenderPlan *plan, Node *node) {
  if (!node || node->trig_end || render_plan_contains(plan, node)) {
    return 1;
  }

  for (int i = 0; i < node->num_inputs && i < MAX_INPUTS; i++) {
    Node *input = (Node *)node->connections[i].source_node_index;
    if (input && !render_plan_add_node(plan, input)) {
      return 0;
    }
  }

  /* Mix-bus sources render before the bus node itself. Prune finished
     (trig_end) sources from the bus list here — the audio thread owns the
     list, so this is the safe place to unlink them. */
  if (node->mix_head) {
    Node **link = &node->mix_head;
    while (*link) {
      Node *source = *link;
      if (source->trig_end) {
        *link = source->mix_next;
        source->mix_next = NULL;
        continue;
      }
      if (!render_plan_add_node(plan, source)) {
        return 0;
      }
      link = &source->mix_next;
    }
  }

  if (!node->frame_perform && !node->write_to_output && !node->bus) {
    return 1;
  }

  if (!render_plan_reserve(plan, plan->len + 1)) {
    return 0;
  }

  AudioRenderOp *op = &plan->ops[plan->len++];
  memset(op, 0, sizeof(*op));
  op->node = node;
  op->state = node_state(node);

  for (int i = 0; i < node->num_inputs && i < MAX_INPUTS; i++) {
    op->inputs[i] = (Node *)node->connections[i].source_node_index;
  }

  return 1;
}

static void render_plan_build(Ctx *ctx) {
  AudioRenderPlan *plan = &ctx->render_plan;
  plan->len = 0;

  for (Node *node = ctx->graph.head; node; node = node->next) {
    if (!render_plan_add_node(plan, node)) {
      break;
    }
  }

  plan->built_generation = ctx->graph.generation;
}

static void render_plan_execute_op(Ctx *ctx, AudioRenderOp *op, int frame_count,
                                   double spf) {
  Node *node = op->node;
  if (!node || node->trig_end) {
    return;
  }

  int frame_offset = clamp_frame_offset(node->frame_offset, frame_count);
  int rendered_frames = frame_count - frame_offset;
  if (rendered_frames <= 0) {
    node->frame_offset = 0;
    return;
  }

  if (node->frame_perform) {
    for (int frame = frame_offset; frame < frame_count; frame++) {
      node->frame_perform(node, op->state, op->inputs, frame, spf);
    }
  }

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

static void render_plan_execute(Ctx *ctx, int frame_count, double spf) {
  AudioRenderPlan *plan = &ctx->render_plan;
  for (int i = 0; i < plan->len; i++) {
    render_plan_execute_op(ctx, &plan->ops[i], frame_count, spf);
  }
}

void write_to_dac(int dac_layout, double *dac_buf, int layout, double *buf,
                  int output_num, int nframes) {
  if (!dac_buf || !buf || dac_layout <= 0 || layout <= 0 || nframes <= 0) {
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
  Node *node = (Node *)node_raw;
  if (!node || !node->output.buf || frame < 0 || frame >= node->output.size ||
      lane < 0) {
    return 0.0;
  }

  int layout = node->output.layout > 0 ? node->output.layout : 1;
  int source_lane = lane < layout ? lane : 0;
  return node->output.buf[(size_t)frame * (size_t)layout + source_lane];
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

  zero_output(ctx->output_buf, frame_count, LAYOUT);

  if (ctx->render_plan.built_generation != ctx->graph.generation) {
    render_plan_build(ctx);
  }

  render_plan_execute(ctx, frame_count, spf);
}

void user_ctx_callback(Ctx *ctx, uint64_t current_tick, int frame_count,
                       double spf) {
  process_audio_events_pre(current_tick, frame_count, &ctx->msg_queue);
  audio_engine_render(ctx, frame_count, spf);
  process_audio_events_post();
}

void node_connect_input(int idx, NodeRef node, NodeRef input) {
  if (!node || idx < 0 || idx >= MAX_INPUTS) {
    return;
  }
  node->connections[idx].input_index = idx;
  node->connections[idx].source_node_index = (uint64_t)input;
  if (idx >= node->num_inputs) {
    node->num_inputs = idx + 1;
  }
}

void plug_input_in_graph(int idx, NodeRef node, NodeRef input) {
  if (!node || idx < 0 || idx >= MAX_INPUTS) {
    return;
  }
  node_connect_input(idx, node, input);
  audio_engine_mark_dirty(get_audio_ctx());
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

NodeRef set_input_buf(int input, NodeRef buf, NodeRef node) {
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
  if (!target || input < 0 || input >= MAX_INPUTS || target->num_inputs <= 0) {
    return NULL;
  }

  Node *bus = (Node *)target->connections[input].source_node_index;
  if (bus && bus->frame_perform == mix_bus_perform && !bus->trig_end) {
    return bus;
  }

  int layout = target->output.layout > 0 ? target->output.layout : 1;
  if (layout == 1 && source && source->output.layout > 1) {
    layout = source->output.layout;
  }

  bus = node_alloc(0, layout, BUF_SIZE, "mix_bus");
  if (!bus) {
    return NULL;
  }
  bus->frame_perform = mix_bus_perform;

  /* Connect directly (same control-thread pattern as
     set_input_buf_immediate) so subsequent bus lookups see it without
     waiting for the audio thread; plug_input_in_graph marks the graph
     dirty so the render plan rebuilds with the bus as the input. */
  plug_input_in_graph(input, target, bus);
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

  /* Route the voice through the msg queue: the audio thread adds it to the
     bus's source list at the block boundary, coherent with play_node
     timing. The voice is not written to the main output. */
  push_msg(
      &ctx.msg_queue,
      (audio_instruction){NODE_MIX_INPUT,
                          tick,
                          {.NODE_MIX_INPUT = {.mixer = bus, .source = node}}});
  return node;
}

NodeRef play_into(NodeRef target, NodeRef node) {
  if (!target || !node) {
    return node;
  }
  int input = target->num_inputs > 0 ? target->num_inputs - 1 : 0;
  return play_into_common(get_tl_tick(), target, input, node);
}

NodeRef play_into_offset(uint64_t tick, NodeRef target, NodeRef node) {
  if (!target || !node) {
    return node;
  }
  int input = target->num_inputs > 0 ? target->num_inputs - 1 : 0;
  return play_into_common(tick, target, input, node);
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
  free(render_ctx.render_plan.ops);
  node->write_to_output = old_write;
  return out;
}

void node_replace(NodeRef a, NodeRef b) {
  if (!a || !b) {
    return;
  }
  Node saved = *a;
  *a = *b;
  a->next = saved.next;
  a->frame_offset = saved.frame_offset;
  a->write_to_output = saved.write_to_output;
  audio_engine_mark_dirty(get_audio_ctx());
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

static SfBuffer *sf_buffers;
static int sf_buffer_next;

static char *sf_path(_String path) {
  if (!path.chars || path.size <= 0) {
    return NULL;
  }

  if (path.chars[0] != '~') {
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
  SfBuffer *buffer = raw;
  return buffer ? &buffer->view : NULL;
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
