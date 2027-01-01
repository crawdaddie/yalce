#include "audio_loop.h"
#include "audio_clock.h"
#include "audio_profile.h"
#include "../../lang/config.h"
#include "../../lang/ylc_datatypes.h"
#include "audio_loop_utils.h"
#include "audio_routing.h"
#include "ctx.h"
#include "engine_core.h"
#include "render_workers.h"
#include "scheduling.h"
#include <soundio/soundio.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#define RING_BUFFER_CAPACITY_SCALING 10

static write_sample_func_t write_sample;
int scheduler_event_loop();

uint64_t get_frame_offset() {
  struct timespec t;
  struct timespec btime = get_block_time();
  uint64_t frame = get_current_sample();
  set_block_time(&t);
  int sample_rate = ctx_sample_rate();
  if (sample_rate <= 0) {
    sample_rate = 48000;
  }
  int frame_offset = get_block_frame_offset(btime, t, sample_rate);
  return frame + frame_offset;
}

static struct timespec start_time;
static struct timespec block_time;

void set_block_time(struct timespec *to_set) {
  clock_gettime(CLOCK_MONOTONIC_RAW, to_set);
}

uint64_t us_offset(struct timespec start, struct timespec end) {
  int64_t delta_ns =
      ((int64_t)end.tv_sec - (int64_t)start.tv_sec) * 1000000000LL +
      ((int64_t)end.tv_nsec - (int64_t)start.tv_nsec);
  if (delta_ns <= 0) {
    return 0;
  }
  return (uint64_t)(delta_ns / 1000);
}

int get_block_frame_offset(struct timespec start, struct timespec end,
                           int sample_rate) {
  if (sample_rate <= 0) {
    return 0;
  }
  double us_per_frame = 1000000.0 / (double)sample_rate;
  uint64_t us = us_offset(start, end);
  return ((int)((double)us / us_per_frame)) % BUF_SIZE;
}

struct timespec get_block_time() { return block_time; }
struct timespec get_start_time() { return start_time; }

typedef struct {
  uint64_t channels;
  double samples[];
} InputFrame;

static struct SoundIo *capture_io;
static struct SoundIoDevice *capture_device;
static struct SoundIoInStream *capture_stream;
static int capture_started;
static struct SoundIoChannelLayout capture_layout;
static int capture_sample_rate;
static double capture_latency;
static _Atomic(Signal *) captures[SOUNDIO_MAX_CHANNELS];
static _Atomic(struct SoundIoRingBuffer *) capture_ring;

static int input_frame_bytes(void) {
  return sizeof(InputFrame) + capture_layout.channel_count * sizeof(double);
}

static const char *preferred_input_device_name = NULL;

static enum SoundIoFormat prioritized_formats[] = {
    SoundIoFormatFloat32NE, SoundIoFormatFloat32FE, SoundIoFormatS32NE,
    SoundIoFormatS32FE,     SoundIoFormatS24NE,     SoundIoFormatS24FE,
    SoundIoFormatS16NE,     SoundIoFormatS16FE,     SoundIoFormatFloat64NE,
    SoundIoFormatFloat64FE, SoundIoFormatU32NE,     SoundIoFormatU32FE,
    SoundIoFormatU24NE,     SoundIoFormatU24FE,     SoundIoFormatU16NE,
    SoundIoFormatU16FE,     SoundIoFormatS8,        SoundIoFormatU8,
    SoundIoFormatInvalid,
};

static int prioritized_sample_rates[] = {
    48000, 44100, 96000, 24000, 0,
};

__attribute__((cold)) __attribute__((noreturn))
__attribute__((format(printf, 1, 2))) static void
panic(const char *format, ...) {
  va_list ap;
  va_start(ap, format);
  vfprintf(stderr, format, ap);
  fprintf(stderr, "\n");
  va_end(ap);
  abort();
}

static int min_int(int a, int b) { return (a < b) ? a : b; }

static double read_input_sample(enum SoundIoFormat format, const char *ptr) {
  switch (format) {
  case SoundIoFormatFloat32NE: {
    float value;
    memcpy(&value, ptr, sizeof(value));
    return value;
  }
  case SoundIoFormatFloat64NE: {
    double value;
    memcpy(&value, ptr, sizeof(value));
    return value;
  }
  case SoundIoFormatS32NE: {
    int32_t value;
    memcpy(&value, ptr, sizeof(value));
    return value / -(double)INT32_MIN;
  }
  case SoundIoFormatS16NE: {
    int16_t value;
    memcpy(&value, ptr, sizeof(value));
    return value / -(double)INT16_MIN;
  }
  default:
    return 0.;
  }
}

static void read_callback(struct SoundIoInStream *instream, int frame_count_min,
                          int frame_count_max) {
  int frames_left = frame_count_max;
  while (frames_left > 0) {
    struct SoundIoChannelArea *areas;
    int frames = frames_left;
    int err = soundio_instream_begin_read(instream, &areas, &frames);
    if (err) {
      panic("Begin read error: %s", soundio_strerror(err));
    }
    if (!frames) {
      break;
    }

    // Commit all channels together so mono sources can form aligned stereo pairs.
    struct SoundIoRingBuffer *ring = atomic_load(&capture_ring);
    int frame_bytes = input_frame_bytes();
    int free_frames = soundio_ring_buffer_free_count(ring) / frame_bytes;
    int count = min_int(frames, free_frames);
    char *out = soundio_ring_buffer_write_ptr(ring);
    uint64_t channels = 0;
    int active[SOUNDIO_MAX_CHANNELS];
    int active_count = 0;
    for (int ch = 0; ch < instream->layout.channel_count; ch++) {
      if (atomic_load(&captures[ch])) {
        channels |= UINT64_C(1) << ch;
        active[active_count++] = ch;
      }
    }

    for (int frame = 0; frame < count; frame++) {
      InputFrame *dest = (InputFrame *)(out + frame * frame_bytes);
      dest->channels = channels;
      for (int i = 0; i < active_count; i++) {
        int ch = active[i];
        dest->samples[ch] = areas ? read_input_sample(instream->format,
                                    areas[ch].ptr + frame * areas[ch].step) : 0.;
      }
    }
    soundio_ring_buffer_advance_write_ptr(ring, count * frame_bytes);

    err = soundio_instream_end_read(instream);
    if (err) {
      panic("End read error: %s", soundio_strerror(err));
    }
    frames_left -= frames;
  }
}

Signal *request_hw_input(int channel) {
  if (!capture_device || channel < 0 || channel >= capture_layout.channel_count) {
    return NULL;
  }

  Signal *input = atomic_load(&captures[channel]);
  if (input) {
    return input;
  }

  // Open capture on the control thread, only after the first input request.
  if (!capture_stream) {
    struct SoundIoInStream *stream = soundio_instream_create(capture_device);
    if (!stream) {
      return NULL;
    }
    stream->format = SoundIoFormatInvalid;
    const enum SoundIoFormat formats[] = {
        SoundIoFormatFloat32NE, SoundIoFormatFloat64NE,
        SoundIoFormatS32NE, SoundIoFormatS16NE};
    for (int i = 0; i < sizeof(formats) / sizeof(formats[0]); i++) {
      if (soundio_device_supports_format(capture_device, formats[i])) {
        stream->format = formats[i];
        break;
      }
    }
    if (stream->format == SoundIoFormatInvalid) {
      fprintf(stderr, "No supported capture sample format\n");
      soundio_instream_destroy(stream);
      return NULL;
    }
    stream->sample_rate = capture_sample_rate;
    stream->layout = capture_layout;
    stream->software_latency = capture_latency;
    stream->read_callback = read_callback;
    int err = soundio_instream_open(stream);
    if (err) {
      fprintf(stderr, "Unable to open input stream: %s\n", soundio_strerror(err));
      soundio_instream_destroy(stream);
      return NULL;
    }
    capture_stream = stream;
  }

  input = calloc(1, sizeof(*input) + BUF_SIZE * sizeof(double));
  if (!input) {
    return NULL;
  }
  *input = (Signal){.layout = 1, .size = BUF_SIZE, .buf = (double *)(input + 1)};

  if (!atomic_load(&capture_ring)) {
    int capacity = get_output_buf_frames(capture_latency, capture_sample_rate) *
                   RING_BUFFER_CAPACITY_SCALING * input_frame_bytes();
    struct SoundIoRingBuffer *ring = soundio_ring_buffer_create(capture_io, capacity);
    if (!ring) {
      free(input);
      return NULL;
    }
    atomic_store(&capture_ring, ring);
  }

  if (!capture_started) {
    int err = soundio_instream_start(capture_stream);
    if (err) {
      fprintf(stderr, "Unable to start input stream: %s\n", soundio_strerror(err));
      free(input);
      return NULL;
    }
    capture_started = 1;
  }
  atomic_store(&captures[channel], input);
  return input;
}

static void read_inputs(int frames) {
  struct SoundIoRingBuffer *ring = atomic_load(&capture_ring);
  if (!ring) {
    return;
  }

  int frame_bytes = input_frame_bytes();
  int available = soundio_ring_buffer_fill_count(ring) / frame_bytes;
  int count = min_int(frames, available);
  const char *data = soundio_ring_buffer_read_ptr(ring);
  for (int ch = 0; ch < capture_layout.channel_count; ch++) {
    Signal *input = atomic_load(&captures[ch]);
    if (!input) {
      continue;
    }

    // Newly requested channels and missing frames produce silence.
    memset(input->buf, 0, frames * sizeof(double));
    for (int frame = 0; frame < count; frame++) {
      const InputFrame *src = (const InputFrame *)(data + frame * frame_bytes);
      if (src->channels & (UINT64_C(1) << ch)) {
        input->buf[frame] = src->samples[ch];
      }
    }
  }
  soundio_ring_buffer_advance_read_ptr(ring, count * frame_bytes);
}

static void write_callback(struct SoundIoOutStream *outstream,
                           int frame_count_min, int frame_count_max) {
  AudioProfileSample profile;
  audio_profile_begin(&profile);

  struct SoundIoChannelArea *areas;
  Ctx *ctx = outstream->userdata;

  static int callback_count = 0;

  double float_sample_rate = outstream->sample_rate;
  double seconds_per_frame = 1.0 / float_sample_rate;
  int frames_left;
  int err;

  frames_left = frame_count_max;

  for (;;) {

    int frame_count = frames_left;
    uint64_t buffer_start_sample = atomic_load(&global_sample_position);
    if ((err =
             soundio_outstream_begin_write(outstream, &areas, &frame_count))) {
      printf("unrecoverable stream error begin write: %s\n",
             soundio_strerror(err));
      exit(1);
    }

    if (!frame_count)
      break;

    int frames_remaining = frame_count;
    int area_frame_offset = 0;
    uint64_t subblock_start_sample = buffer_start_sample;

    while (frames_remaining > 0) {
      int subframes = min_int(frames_remaining, BUF_SIZE);
      static int last_subframes = -1;
      if (subframes != last_subframes) {
        fprintf(stderr, "Audio engine frames: %d\n", subframes);
        last_subframes = subframes;
      }

      read_inputs(subframes);

      set_block_time(&block_time);
      atomic_store(&global_sample_position, subblock_start_sample);
      user_ctx_callback(ctx, subblock_start_sample, subframes,
                        seconds_per_frame);

      record_write(ctx->output_buf, subframes, ctx->main_vol);

      int sample_idx;
      double sample;
      for (int channel = 0; channel < 2; channel += 1) {
        char *write_ptr =
            areas[channel].ptr + (area_frame_offset * areas[channel].step);
        for (int frame = 0; frame < subframes; frame += 1) {
          sample_idx = LAYOUT * frame + channel;
          sample = ctx->output_buf[sample_idx];
          write_sample(write_ptr, ctx->main_vol * sample);
          write_ptr += areas[channel].step;
        }
      }

      frames_remaining -= subframes;
      area_frame_offset += subframes;
      subblock_start_sample += subframes;
    }

    if ((err = soundio_outstream_end_write(outstream))) {
      if (err == SoundIoErrorUnderflow) {
        audio_profile_underrun(PROFILE_UNDERFLOW_WRITE);
        audio_profile_end(frame_count_max - frames_left + frame_count,
                          seconds_per_frame);
        audio_clock_invalidate();
        return;
      }
      printf("unrecoverable stream error end write: %s\n",
             soundio_strerror(err));
      exit(1);
    }

    // Latency refers to the next frame after end_write, not the render cursor.
    double before = audio_clock_now();
    double latency;
    int latency_error = soundio_outstream_get_latency(outstream, &latency);
    double after = audio_clock_now();
    if (latency_error || !isfinite(latency) || latency < 0.) {
      audio_clock_invalidate();
    } else {
      audio_clock_publish(buffer_start_sample + frame_count,
                          before + (after - before) / 2. + latency,
                          outstream->sample_rate);
    }

    frames_left -= frame_count;

    // static int debug_counter = 0;
    // if (debug_counter++ % 100 == 0) {
    //   uint64_t before = atomic_load(&global_sample_position);
    //   atomic_fetch_add(&global_sample_position, frame_count);
    //   uint64_t after = atomic_load(&global_sample_position);
    //   // fprintf(stderr, "Audio callback: frame_count=%d, pos %llu ->
    //   %llu\n",
    //   //         frame_count, before, after);
    // } else {
    // }
    atomic_store(&global_sample_position, buffer_start_sample + frame_count);
    if (frames_left <= 0)
      break;
  }
  audio_profile_end(frame_count_max - frames_left, seconds_per_frame);
}

static void underflow_callback(struct SoundIoOutStream *outstream) {
  audio_clock_invalidate();
  if (audio_profile_underrun(PROFILE_UNDERFLOW_NOTICE)) {
    return;
  }
  static int count = 0;
  fprintf(stderr, "underflow %d\n", ++count);
}

struct SoundIoDevice *get_input_device(struct SoundIo *soundio,
                                       const char *in_device_id) {

  if (preferred_input_device_name) {

    for (int i = 0; i < soundio_input_device_count(soundio); i += 1) {
      struct SoundIoDevice *device = soundio_get_input_device(soundio, i);
      // printf("nae: %s %s\n", device->name, preferred_input_device_name);
      if (strcmp(device->name, preferred_input_device_name) == 0) {
        return device;
      }
    }
    panic("Preferred input device %s not found\n", preferred_input_device_name);
  }
  bool in_raw = false;
  int default_in_device_index = soundio_default_input_device_index(soundio);
  if (default_in_device_index < 0) {
    panic("no input device found");
  }

  // Find the input device
  int in_device_index = default_in_device_index;
  if (in_device_id) {
    bool found = false;
    for (int i = 0; i < soundio_input_device_count(soundio); i += 1) {

      struct SoundIoDevice *device = soundio_get_input_device(soundio, i);

      if (device->is_raw == in_raw && strcmp(device->id, in_device_id) == 0) {
        in_device_index = i;
        found = true;
        soundio_device_unref(device);
        break;
      }
      soundio_device_unref(device);
    }

    if (!found)
      panic("invalid input device id: %s", in_device_id);
  }

  struct SoundIoDevice *in_device =
      soundio_get_input_device(soundio, in_device_index);
  if (!in_device)
    panic("could not get input device: out of memory");
  return in_device;
}

struct SoundIoDevice *get_output_device(struct SoundIo *soundio,
                                        const char *out_device_id) {
  bool out_raw = false;

  int default_out_device_index = soundio_default_output_device_index(soundio);

  // // Prefer Scarlett if available
  // for (int i = 0; i < soundio_output_device_count(soundio); i++) {
  //   struct SoundIoDevice *device = soundio_get_output_device(soundio, i);
  //   if (strstr(device->name, "Scarlett") != NULL) {
  //     default_out_device_index = i;
  //     soundio_device_unref(device);
  //     break;
  //   }
  //   soundio_device_unref(device);
  // }

  if (default_out_device_index < 0)
    panic("no output device found");

  int out_device_index = default_out_device_index;
  if (out_device_id) {
    bool found = false;
    for (int i = 0; i < soundio_output_device_count(soundio); i++) {

      struct SoundIoDevice *device = soundio_get_output_device(soundio, i);

      if (device->is_raw == out_raw && strcmp(device->id, out_device_id) == 0) {
        out_device_index = i;
        found = true;
        soundio_device_unref(device);
        break;
      }
      soundio_device_unref(device);
    }
    if (!found)
      panic("invalid output device id: %s", out_device_id);
  }

  struct SoundIoDevice *out_device =
      soundio_get_output_device(soundio, out_device_index);
  if (!out_device)
    panic("could not get output device: out of memory");
  return out_device;
}

void print_device_info(struct SoundIoDevice *in_device,
                       struct SoundIoDevice *out_device) {
  fprintf(stderr, ANSI_COLOR_RED);

  fprintf(stderr, "Input device: %s\n", in_device->name);
  fprintf(stderr, "Output device: %s\n", out_device->name);

  fprintf(stderr, "Input device has %d channels: ",
          in_device->current_layout.channel_count);
  for (int i = 0; i < in_device->current_layout.channel_count; i++) {
    fprintf(stderr, "%d%s", i + 1,
            (i < in_device->current_layout.channel_count - 1) ? "," : "");
  }
  fprintf(stderr, "\n");

  fprintf(stderr, "Output device has %d channels: ",
          out_device->current_layout.channel_count);
  for (int i = 0; i < out_device->current_layout.channel_count; i++) {
    fprintf(stderr, "%d%s", i + 1,
            (i < out_device->current_layout.channel_count - 1) ? "," : "");
  }
  fprintf(stderr, "\n");

  fprintf(stderr,
          "Input device software latency - min: %.4f sec, max: %.4f sec, "
          "current: %.4f sec\n",
          in_device->software_latency_min, in_device->software_latency_max,
          in_device->software_latency_current);
  fprintf(stderr,
          "Output device software latency - min: %.4f sec, max: %.4f sec, "
          "current: %.4f sec\n",
          out_device->software_latency_min, out_device->software_latency_max,
          out_device->software_latency_current);

  fprintf(stderr, ANSI_COLOR_RESET);
}

void get_sample_rate(struct SoundIoDevice *in_device,
                     struct SoundIoDevice *out_device, int *sr) {

  int *sample_rate;
  for (sample_rate = prioritized_sample_rates; *sample_rate; sample_rate += 1) {
    if (soundio_device_supports_sample_rate(in_device, *sample_rate) &&
        soundio_device_supports_sample_rate(out_device, *sample_rate)) {
      break;
    }
  }
  if (!*sample_rate)
    panic("incompatible sample rates");
  *sr = *sample_rate;
}

void get_format(struct SoundIoDevice *in_device,
                struct SoundIoDevice *out_device, enum SoundIoFormat *f) {
  enum SoundIoFormat *fmt;
  for (fmt = prioritized_formats; *fmt != SoundIoFormatInvalid; fmt += 1) {
    if (soundio_device_supports_format(in_device, *fmt) &&
        soundio_device_supports_format(out_device, *fmt)) {
      break;
    }
  }
  if (*fmt == SoundIoFormatInvalid)
    panic("incompatible sample formats");
  *f = *fmt;
}
void print_available_devices(struct SoundIo *soundio) {
  fprintf(stderr, ANSI_COLOR_GREEN);

  fprintf(stderr, "Input devices:\n");
  for (int i = 0; i < soundio_input_device_count(soundio); i++) {
    struct SoundIoDevice *device = soundio_get_input_device(soundio, i);
    fprintf(stderr, "  %d: %s%s%s\n", i, device->name,
            device->is_raw ? " (raw)" : "",
            i == soundio_default_input_device_index(soundio) ? " (default)"
                                                             : "");
    soundio_device_unref(device);
  }

  fprintf(stderr, "Output devices:\n");
  for (int i = 0; i < soundio_output_device_count(soundio); i++) {
    struct SoundIoDevice *device = soundio_get_output_device(soundio, i);
    fprintf(stderr, "  %d: %s%s%s\n", i, device->name,
            device->is_raw ? " (raw)" : "",
            i == soundio_default_output_device_index(soundio) ? " (default)"
                                                              : "");
    soundio_device_unref(device);
  }

  fprintf(stderr, ANSI_COLOR_RESET);
}

static struct SoundIoOutStream *live_output;

void ylc_stop_output(void) {
  if (live_output) {
    soundio_outstream_destroy(live_output);
    live_output = NULL;
  }
}

int start_audio() {

  enum SoundIoBackend backend = SoundIoBackendNone;
  const char *in_device_id = NULL;
  const char *out_device_id = NULL;
  bool in_raw = false;
  bool out_raw = false;

  struct SoundIo *soundio = soundio_create();
  if (!soundio)
    panic("out of memory");

  int err = (backend == SoundIoBackendNone)
                ? soundio_connect(soundio)
                : soundio_connect_backend(soundio, backend);
  if (err)
    panic("error connecting: %s", soundio_strerror(err));

  soundio_flush_events(soundio);
  print_available_devices(soundio);

  struct SoundIoDevice *in_device = get_input_device(soundio, in_device_id);
  struct SoundIoDevice *out_device = get_output_device(soundio, out_device_id);

  print_device_info(in_device, out_device);

  struct SoundIoChannelLayout out_layout;
  struct SoundIoChannelLayout in_layout;

  validate_in_layout(in_device, &in_layout);
  validate_out_layout(out_device, &out_layout);

  int sample_rate;
  get_sample_rate(in_device, out_device, &sample_rate);

  enum SoundIoFormat fmt;
  get_format(in_device, out_device, &fmt);

  struct SoundIoOutStream *outstream = soundio_outstream_create(out_device);
  if (!outstream)
    panic("out of memory");

  audio_clock_invalidate();
  init_ctx();
  outstream->userdata = &ctx;
  outstream->format = fmt;
  outstream->sample_rate = sample_rate;
  outstream->layout = out_layout;
  outstream->write_callback = write_callback;
  outstream->underflow_callback = underflow_callback;

#ifndef __APPLE__
  outstream->software_latency = 0.006;
#endif

  set_out_format(out_device, outstream, &write_sample);

  if ((err = soundio_outstream_open(outstream))) {
    fprintf(stderr, "unable to open output stream: %s", soundio_strerror(err));
    return 1;
  }

  double actual_latency = outstream->software_latency;
  int output_buf_frames =
      get_output_buf_frames(actual_latency, outstream->sample_rate);
  double *new_output_buf =
      realloc(ctx.output_buf, sizeof(double) * output_buf_frames * LAYOUT);
  if (!new_output_buf) {
    panic("unable to allocate output buffer");
  }
  ctx.output_buf = new_output_buf;
  ctx.output_buf_capacity = output_buf_frames;
  fprintf(stderr, ANSI_COLOR_RED "Actual output latency: %.4f sec\n",
          actual_latency);

  capture_io = soundio;
  capture_device = in_device;
  capture_layout = in_layout;
  capture_sample_rate = sample_rate;
  capture_latency = actual_latency;

  print_routing_setup(outstream);

  ctx.sample_rate = outstream->sample_rate;
  ctx.spf = 1.0 / outstream->sample_rate;

  fprintf(stderr, "\nStarting streams...\n");

  if ((err = soundio_outstream_start(outstream))) {
    panic("unable to start output device: %s", soundio_strerror(err));
  }
  live_output = outstream;
  set_block_time(&start_time);
  return 0;
}

void set_input_device(_String name) {
  preferred_input_device_name = name.chars;
}
static int audio_started = 0;

int ylc_audio_running(void) { return audio_started; }

int init_audio() {
  if (audio_started) {
    return 0;
  }

  ylc_config.interactive_mode = true;
  render_workers_init();
  audio_profile_init();

  if (start_audio() != 0 || audio_clock_wait() < 0) {
    panic("Audio presentation clock unavailable");
  }

  scheduler_event_loop();

  audio_started = 1;
  // midi_setup();

  return 0;
}

// __attribute__((constructor)) static void ylc_engine_init(void) {
//   if (ylc_mir_program || ylc_mir_ctx || ylc_jit_ctx || ylc_jit_module ||
//       ylc_jit_builder) {
//     return;
//   }
//   ylc_runtime_load_fn = (YlcRuntimeLoadFn)init_audio;
//   ylc_config.interactive_mode = true;
// }
