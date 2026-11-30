#include "overbridge.h"
#include "stream.h"
#include "../../engine/audio_clock.h"
#include "../../engine/engine_core.h"
#include "../../engine/midi.h"
#include "../../engine/scheduling.h"
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

enum { US_PER_SECOND = 1000000, MONO = 1, STEREO = 2 };
enum {
  CAL_HITS = 16, CAL_HZ = 16, CAL_VELOCITY = 100,
  MIDI_CHANNELS = 16, MIDI_DATA_MAX = 127
};
enum {
  CAL_IDLE, CAL_BUSY, CAL_RECORDING, CAL_COMPLETE, CAL_CANCEL
};
static const double CAL_INTERVAL = 1. / CAL_HZ;
static const double CAL_LEAD = 0.15;
static const double CAL_GATE = 0.03;
static const double CAL_NOISE_SECONDS = 0.05;
static const double CAL_QUIET_SECONDS = 0.002;
static const double CAL_THRESHOLD = 0.1;
static const double CAL_NOISE_GAIN = 8.;
static const double CAL_MIN_LEVEL = 1e-5;
static const double CAL_TIMEOUT_MARGIN = 2.;

typedef struct {
  atomic_int state;
  atomic_int offset;
  float *samples;
  int frames;
  int first;
  int layout;
  uint64_t start;
} Calibration;

typedef struct ObDevice {
  ObStream *stream;
  Node *source;
  Node *monitor;
  Node **mono;
  Node **stereo;
  int *indices;
  _Atomic float *peaks;
  float *samples;
  int channels;
  int cursor;
  Calibration calibration;
  struct ObDevice *next;
} ObDevice;

static ObDevice *devices;

static void capture_calibration(ObDevice *device, uint64_t tick) {
  Calibration *cal = &device->calibration;
  int state = atomic_load_explicit(&cal->state, memory_order_acquire);
  if (state == CAL_CANCEL) {
    atomic_store_explicit(&cal->state, CAL_IDLE, memory_order_release);
    return;
  }
  if (state != CAL_RECORDING || tick < cal->start) {
    return;
  }
  uint64_t index = tick - cal->start;
  if (index < (uint64_t)cal->frames) {
    float peak = 0.f;
    for (int side = 0; side < cal->layout; side++) {
      float sample = fabsf(device->samples[
          device->cursor * device->channels + cal->first + side]);
      if (!isfinite(sample)) {
        peak = NAN;
        break;
      }
      peak = fmaxf(peak, sample);
    }
    cal->samples[index] = peak;
  }
  if (index >= (uint64_t)cal->frames - 1) {
    atomic_store_explicit(&cal->state, CAL_COMPLETE, memory_order_release);
  }
}

static void meter_capture(ObDevice *device) {
  for (int channel = 0; channel < device->channels; channel++) {
    float peak = 0.f;
    for (int frame = 0; frame < BUF_SIZE; frame++) {
      float sample = fabsf(device->samples[frame * device->channels + channel]);
      if (sample > peak) {
        peak = sample;
      }
    }
    atomic_store_explicit(&device->peaks[channel], peak, memory_order_relaxed);
  }
}

static void capture_frame(void *raw, void *state, void *inputs,
                          int frame, double spf) {
  (void)inputs;
  (void)spf;
  Node *node = raw;
  ObDevice *device = state;
  if (device->cursor == BUF_SIZE) {
    // Tie USB drift correction to the playback presentation clock.
    AudioClock clock;
    double time = audio_clock_now();
    if (audio_clock_read(&clock) == 0) {
      long double sample = (long double)get_current_sample() + frame;
      time = clock.time + (sample - clock.sample) / clock.sample_rate;
    }
    if (ob_stream_read(device->stream, (uint64_t)(time * US_PER_SECOND),
                       device->samples) < 0) {
      memset(device->samples, 0, BUF_SIZE * device->channels * sizeof(float));
    }
    meter_capture(device);
    device->cursor = 0;
  }
  capture_calibration(device, get_current_sample() + frame);
  for (int channel = 0; channel < device->channels; channel++) {
    node->output.buf[frame * device->channels + channel] =
        device->samples[device->cursor * device->channels + channel];
  }
  device->cursor++;
}

static void channel_frame(void *raw, void *state, void *raw_inputs,
                          int frame, double spf) {
  (void)spf;
  Node *node = raw;
  Node **inputs = raw_inputs;
  int first = *(int *)state;
  for (int side = 0; side < node->output.layout; side++) {
    node->output.buf[frame * node->output.layout + side] =
        inputs[0]->output.buf[frame * inputs[0]->output.layout + first + side];
  }
}

static void close_devices(void) {
  for (ObDevice *device = devices; device; device = device->next) {
    ob_stream_close(device->stream);
  }
}

static void *ready_device(ObDevice *device) {
  if (ob_wait(device) == OB_RUNNING) {
    return device;
  }
  fprintf(stderr, "Overwitch: calibration failed for %s\n",
          ob_stream_name(device->stream));
  ob_close(device);
  return NULL;
}

void *ob_open(const char *name) {
  if (!name || !*name) {
    return NULL;
  }
  // REPL module lookups share capture; closed handles can be reopened safely.
  for (ObDevice *device = devices; device; device = device->next) {
    if (strcmp(ob_stream_name(device->stream), name) == 0 &&
        ob_stream_status(device->stream) != OB_CLOSED) {
      return ready_device(device);
    }
  }

  ObDevice *device = calloc(1, sizeof(*device));
  if (!device) {
    return NULL;
  }
  device->stream = ob_stream_open(name, ctx_sample_rate(), BUF_SIZE);
  if (!device->stream) {
    free(device);
    return NULL;
  }
  device->channels = ob_stream_channels(device->stream);
  atomic_init(&device->calibration.state, CAL_IDLE);
  atomic_init(&device->calibration.offset, -1);
  device->source = multi_chan_inlet(device->channels, 0.);
  device->monitor = multi_chan_inlet(MONO, 0.);
  device->mono = calloc(device->channels, sizeof(*device->mono));
  device->stereo = calloc(device->channels, sizeof(*device->stereo));
  device->indices = calloc(device->channels, sizeof(*device->indices));
  device->peaks = calloc(device->channels, sizeof(*device->peaks));
  device->samples = calloc(BUF_SIZE * device->channels, sizeof(float));
  if (!device->source || !device->monitor || !device->mono || !device->stereo ||
      !device->indices || !device->peaks || !device->samples) {
    goto fail;
  }
  for (int channel = 0; channel < device->channels; channel++) {
    device->indices[channel] = channel;
    atomic_init(&device->peaks[channel], 0.f);
  }
  device->source->frame_perform = capture_frame;
  device->source->state_ptr = device;
  device->cursor = BUF_SIZE;
  // A silent graph root keeps capture calibrating before any channel is routed.
  node_connect_input(0, device->monitor, device->source);
  if (!play_node(device->monitor)) {
    goto fail;
  }
  if (!devices) {
    atexit(close_devices);
  }
  device->next = devices;
  devices = device;
  return ready_device(device);

fail:
  free(device->source);
  free(device->monitor);
  free(device->mono);
  free(device->stereo);
  free(device->indices);
  free(device->peaks);
  free(device->samples);
  ob_stream_free(device->stream);
  free(device);
  return NULL;
}

static Node *channel_node(ObDevice *device, int first, int layout) {
  if (!device || first < 0 || first > device->channels - layout) {
    return NULL;
  }
  Node **slot = layout == MONO ? &device->mono[first] : &device->stereo[first];
  if (*slot) {
    return *slot;
  }
  Node *node = multi_chan_inlet(layout, 0.);
  if (!node) {
    return NULL;
  }
  node->frame_perform = channel_frame;
  node->state_ptr = &device->indices[first];
  node_connect_input(0, node, device->source);
  *slot = node;
  return node;
}

void *ob_channel(void *device, int channel) {
  return channel_node(device, channel, MONO);
}

void *ob_stereo(void *device, int first) {
  return channel_node(device, first, STEREO);
}

int ob_channels(void *raw) {
  ObDevice *device = raw;
  return device ? device->channels : 0;
}

void ob_list_channels(void *raw) {
  ObDevice *device = raw;
  if (!device) {
    return;
  }
  for (int channel = 0; channel < device->channels; channel++) {
    printf("%d: %s\n", channel,
           ob_stream_channel_name(device->stream, channel));
  }
}

double ob_level(void *raw, int channel) {
  ObDevice *device = raw;
  if (!device || channel < 0 || channel >= device->channels) {
    return 0.;
  }
  return atomic_load_explicit(&device->peaks[channel], memory_order_relaxed);
}

int ob_status(void *raw) {
  ObDevice *device = raw;
  return ob_stream_status(device ? device->stream : NULL);
}

int ob_wait(void *raw) {
  ObDevice *device = raw;
  return ob_stream_wait(device ? device->stream : NULL);
}

static int compare_offsets(const void *left, const void *right) {
  int a = *(const int *)left;
  int b = *(const int *)right;
  return (a > b) - (a < b);
}

static int calibration_result(Calibration *cal, int rate, int lead, int interval) {
  int offsets[CAL_HITS];
  int count = 0;
  int noise_frames = (int)lround(rate * CAL_NOISE_SECONDS);
  int quiet_frames = (int)lround(rate * CAL_QUIET_SECONDS);
  double noise = 0.;
  for (int frame = lead - noise_frames; frame < lead; frame++) {
    if (!isfinite(cal->samples[frame])) {
      return -1;
    }
    noise += cal->samples[frame];
  }
  noise /= noise_frames;
  double captured_peak = 0.;
  for (int hit = 0; hit < CAL_HITS; hit++) {
    int onset = lead + hit * interval;
    double peak = 0.;
    for (int frame = onset; frame < onset + interval; frame++) {
      double value = cal->samples[frame];
      if (!isfinite(value) || value >= 1.) {
        fprintf(stderr, "Overwitch: invalid or clipped calibration audio\n");
        return -1;
      }
      peak = fmax(peak, value);
    }
    captured_peak = fmax(captured_peak, peak);
    double threshold = fmax(CAL_MIN_LEVEL,
        fmax(peak * CAL_THRESHOLD, noise * CAL_NOISE_GAIN));
    // Quiet gaps distinguish new hits from tails crossing a MIDI deadline.
    int quiet = 0;
    for (int frame = onset - quiet_frames; frame < onset + interval; frame++) {
      if (cal->samples[frame] <= threshold) {
        quiet++;
        continue;
      }
      if (frame >= onset && quiet >= quiet_frames) {
        offsets[count++] = frame - onset;
        break;
      }
      quiet = 0;
    }
  }
  if (count != CAL_HITS) {
    fprintf(stderr,
        "Overwitch: detected %d/%d calibration hits (peak %.6f, noise %.6f); "
        "check the active pattern, MIDI receive channel, and calibration sound\n",
        count, CAL_HITS, captured_peak, noise);
    return -1;
  }
  qsort(offsets, count, sizeof(*offsets), compare_offsets);
  double sum = 0.;
  for (int hit = 0; hit < count; hit++) {
    sum += offsets[hit];
  }
  double mean = sum / count;
  double median = (offsets[count / 2 - 1] + offsets[count / 2]) * 0.5;
  double residual = fmax(median - offsets[0], offsets[count - 1] - median);
  fprintf(stderr,
      "Overwitch MIDI latency: mean %.3f samples (%.3f ms), median %.3f, "
      "range %d..%d, max residual %.3f samples\n",
      mean, mean * 1000. / rate, median, offsets[0], offsets[count - 1], residual);
  return (int)lround(mean);
}

int ob_latency_samples(void *raw) {
  ObDevice *device = raw;
  return device ? atomic_load_explicit(&device->calibration.offset,
                                      memory_order_relaxed) : -1;
}

int ob_calibrate(void *raw, int destination, int channel, int first,
                 int layout, double note) {
  ObDevice *device = raw;
  AudioClock clock;
  if (!device || destination <= 0 || channel < 0 || channel >= MIDI_CHANNELS ||
      (layout != MONO && layout != STEREO) || first < 0 ||
      first > device->channels - layout || !isfinite(note) ||
      note < 0. || note > MIDI_DATA_MAX || floor(note) != note ||
      ob_status(device) != OB_RUNNING || audio_clock_read(&clock) != 0 ||
      clock.sample_rate <= 0) {
    return -1;
  }
  Calibration *cal = &device->calibration;
  int state = atomic_load_explicit(&cal->state, memory_order_acquire);
  if (state != CAL_IDLE && state != CAL_COMPLETE) {
    return -1;
  }
  if (!atomic_compare_exchange_strong(&cal->state, &state, CAL_BUSY)) {
    return -1;
  }
  atomic_store(&cal->offset, -1);
  int rate = clock.sample_rate;
  int lead = (int)lround(rate * CAL_LEAD);
  int interval = (int)lround(rate * CAL_INTERVAL);
  cal->frames = lead + (CAL_HITS + 1) * interval;
  float *samples = realloc(cal->samples, cal->frames * sizeof(*cal->samples));
  if (!samples) {
    atomic_store(&cal->state, CAL_IDLE);
    return -1;
  }
  cal->samples = samples;
  memset(cal->samples, 0, cal->frames * sizeof(*cal->samples));
  cal->first = first;
  cal->layout = layout;
  cal->start = get_current_sample() + 2 * BUF_SIZE;
  fprintf(stderr,
      "Overwitch: measuring MIDI latency (%d notes at %.2f Hz, MIDI channel %d, "
      "capture channels %d..%d)...\n",
      CAL_HITS, 1. / CAL_INTERVAL, channel + 1, first, first + layout - 1);
  atomic_store_explicit(&cal->state, CAL_RECORDING, memory_order_release);

  for (int hit = 0; hit < CAL_HITS; hit++) {
    uint64_t tick = cal->start + lead + (uint64_t)hit * interval;
    if (midi_note_at(destination, channel, note, CAL_VELOCITY, CAL_GATE, tick) < 0) {
      atomic_store_explicit(&cal->state, CAL_CANCEL, memory_order_release);
      fprintf(stderr, "Overwitch: calibration MIDI submission failed\n");
      return -1;
    }
  }
  double deadline = audio_clock_now() + (double)cal->frames / rate + CAL_TIMEOUT_MARGIN;
  const struct timespec poll = {.tv_nsec = 1000000};
  while (atomic_load_explicit(&cal->state, memory_order_acquire) != CAL_COMPLETE) {
    if (audio_clock_now() > deadline) {
      atomic_store_explicit(&cal->state, CAL_CANCEL, memory_order_release);
      fprintf(stderr, "Overwitch: MIDI calibration capture timed out\n");
      return -1;
    }
    nanosleep(&poll, NULL);
  }
  AudioClock current;
  if (ob_status(device) != OB_RUNNING || audio_clock_read(&current) != 0 ||
      current.generation != clock.generation || current.sample_rate != rate) {
    return -1;
  }
  int offset = calibration_result(cal, rate, lead, interval);
  atomic_store_explicit(&cal->offset, offset, memory_order_relaxed);
  return offset;
}

void ob_close(void *raw) {
  ObDevice *device = raw;
  if (!device) {
    return;
  }
  // shortcut: retain handles and nodes; reclaim when the graph owns destructors.
  ob_stream_close(device->stream);
}
