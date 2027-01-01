#ifndef _ENGINE_CTX_H
#define _ENGINE_CTX_H
#include "audio_instructions.h"
#include "common.h"
#include "node.h"
#include <stdint.h>
#include <stddef.h>
#include <stdatomic.h>

#define CTX_SCOPE_RING_SIZE 8192
#define CTX_SCOPE_CHANNELS 2

typedef struct {
  Node *head;
  Node *tail;
  unsigned generation;
} node_group_state;

typedef struct {
  int frames;
  int trials;
  double serial;
  double parallel;
} DispatchCost;

typedef struct {
  Node *node;
  void *state;
  Node *inputs[MAX_INPUTS];
  int dsp_stage;
  int worker_span;
  int render_offset;
  int worker_region;
  int worker_chains;
  int worker_lanes;
  int worker_deps;
  int worker_group_size;
  size_t worker_edge;
  int worker_pending;
  int worker_ready;
  DispatchCost cost;
} AudioRenderOp;

typedef struct {
  int target;
  size_t next;
} AudioRenderEdge;

enum { DEFAULT_AUDIO_WORKERS = 8 };
enum { LIVE_RENDER_OPS = 4096, INDEX_SLOTS_PER_OP = 2 };

typedef struct {
  Node *node;
  Node **mix_link;
  int input;
  int previous;
} RenderVisit;

typedef struct {
  RenderVisit *path;
  int path_capacity;
  AudioRenderOp *ops;
  Node *record_source;
  int len;
  int capacity;
  int *index;
  unsigned built_generation;
  int stage_count;
  bool fixed;
  bool trace;
  AudioRenderEdge *worker_edges;
  size_t worker_edge_count;
  size_t worker_edge_capacity;
} AudioRenderPlan;

typedef struct {
  double *output_buf;
  int output_buf_capacity;
  int output_buf_frames;

  node_group_state graph;
  AudioRenderPlan render_plan;
  int sample_rate;
  double spf;
  audio_instructions_queue msg_queue;
  int **sig_to_hw_in_map;
  double main_vol;
} Ctx;

extern Ctx ctx;

Ctx *get_audio_ctx();

void init_ctx();

void user_ctx_callback(Ctx *ctx, uint64_t current_tick, int nframes,
                       double seconds_per_frame);

int ctx_sample_rate();
double ctx_spf();
void set_main_vol(double vol);
int ctx_main_out_size();
int ctx_main_out_frames();
int ctx_main_scope_read(double *dst, int max_frames);
void ctx_main_scope_publish(Ctx *ctx, int frames);

void audio_ctx_add(Node *ensemble);
void audio_ctx_add_before(Node *target, Node *node);
void audio_ctx_mark_dirty(void);

#endif
