#ifndef _ENGINE_CORE_H
#define _ENGINE_CORE_H

#include "../../lang/ylc_datatypes.h"
#include "ctx.h"
#include "node.h"
#include <stdint.h>

void audio_engine_render(Ctx *ctx, int frame_count, double spf);
void audio_engine_mark_dirty(Ctx *ctx);
NodeRef audio_worker_safe(NodeRef node);

void write_to_dac(int dac_layout, double *dac_buf, int layout, double *buf,
                  int output_num, int nframes);
double ylc_read_inlet_node(void *node_raw, int64_t frame);
double ylc_read_inlet_node_lane_i32(void *node_raw, int frame, int lane);

NodeRef play_node(NodeRef node);
NodeRef play_node_offset(uint64_t tick, NodeRef node);
NodeRef play_node_before(NodeRef target, NodeRef node);
NodeRef play_node_dur(uint64_t tick, double dur, int gate_in, NodeRef node);

NodeRef set_input_scalar(NodeRef node, int input, double value);
NodeRef set_input_scalar_offset(NodeRef node, int input, uint64_t tick,
                                double value);
NodeRef set_input_trig(NodeRef node, int input);
NodeRef set_input_trig_offset(NodeRef node, int input, uint64_t tick);
NodeRef set_buf(NodeRef node, int param, void *buffer);
void bind_buf(NodeRef node, int param, int state_offset, void *buffer);
NodeRef set_input_buf(int input, NodeRef buf, NodeRef node);
NodeRef set_input_buf_immediate(int input, NodeRef buf, NodeRef node);

NodeRef const_sig(double value);
void node_connect_input(int idx, NodeRef node, NodeRef input);
void plug_input_in_graph(int idx, NodeRef node, NodeRef input);
NodeRef pipe_into(NodeRef filter, int idx, NodeRef node);

double midi_to_freq(int midi_note);
double dmidi_to_freq(double midi_note);
double semi_to_ratio(int semitones);

double *ctx_main_out(void);
int ctx_main_out_size(void);
int ctx_main_out_frames(void);
int ctx_main_scope_read(double *dst, int max_frames);
void ctx_main_scope_publish(Ctx *ctx, int frames);
SignalRef node_out(NodeRef node);
double *sig_raw(SignalRef sig);
int sig_size(SignalRef sig);
int sig_layout(SignalRef sig);

struct arr {
  int size;
  void *data;
};

NodeRef inlet(double default_val);
NodeRef hw_inlet(int idx);
NodeRef multi_chan_inlet(int layout, double default_val);
NodeRef buf_ref(NodeRef buf);

NodeRef array_to_buf(struct arr a);
NodeRef render_to_buf(int frames, NodeRef node);
void node_replace(NodeRef a, NodeRef b);
NodeRef null_synth_node(void);
NodeRef chain(NodeRef tail);
NodeRef play_node_offset_w_kill(uint64_t tick, double dur, int gate_in,
                                NodeRef node);
NodeRef play_into(NodeRef target, NodeRef node);
NodeRef play_into_offset(uint64_t tick, NodeRef target, NodeRef node);
NodeRef play_into_idx(NodeRef target, int idx, NodeRef node);

void set_main_vol(double vol);

// A zero duration records until stop; one take may be active at a time.
int record_start(_String filename, double seconds);
bool record_node_start(_String filename, NodeRef node);
bool record_finish(void);
bool record_init(void);
bool record_main(void);
bool record_node(NodeRef node);
_String record_path(void);
bool record_begin_at(uint64_t tick);
bool record_end_at(uint64_t tick);
bool record_begin(void);
bool record_end(void);
bool record_wait(void);
void record_stop(void);
void record_write(const double *samples, int frames, double volume);

NodeRef load_soundfile(_String filename);

int load_sf_buffer(_String filename);
void *load_sf_buffer_path(_String filename);
void *sf_buffer(int index);
_DoubleArray sf_buffer_data(void *buffer);
int sf_buffer_frames(void *buffer);
int sf_buffer_channels(void *buffer);
int sf_buffer_samplerate(void *buffer);
#endif
