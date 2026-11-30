#include "stream.h"
#include <jack/ringbuffer.h>
#include <overwitch.h>
#include <pthread.h>
#include <sched.h>
#include <samplerate.h>
#include <stdio.h>
#include <stdatomic.h>
#include <string.h>
#include <time.h>

enum {
  RING_FRAMES = 16384,
  US_PER_SECOND = 1000000,
  NS_PER_US = 1000,
  XRUN_PERIODS = 2
};
static const double START_FADE_SECONDS = 0.01;

struct ObStream {
  struct ow_device_desc desc;
  struct ow_resampler *resampler;
  struct ow_context context;
  pthread_mutex_t mutex;
  int frames;
  int sample_rate;
  uint64_t last_time;
  uint32_t fade_frame;
  atomic_int clock_ready;
  ow_dll_overbridge_update_t clock_update;
  struct ObStream *next;
  enum { STREAM_IDLE, STREAM_STARTED } state;
};

static pthread_mutex_t streams_mutex = PTHREAD_MUTEX_INITIALIZER;
static ObStream *streams;

static void clock_update(void *dll, uint32_t frames, uint64_t time) {
  pthread_mutex_lock(&streams_mutex);
  for (ObStream *stream = streams; stream; stream = stream->next) {
    if (stream->context.dll == dll) {
      stream->clock_update(dll, frames, time);
      atomic_store_explicit(&stream->clock_ready, 1, memory_order_release);
      break;
    }
  }
  pthread_mutex_unlock(&streams_mutex);
}

static void unregister_stream(ObStream *stream) {
  pthread_mutex_lock(&streams_mutex);
  ObStream **link = &streams;
  while (*link && *link != stream) {
    link = &(*link)->next;
  }
  if (*link) {
    *link = stream->next;
  }
  pthread_mutex_unlock(&streams_mutex);
}

static uint64_t stream_time(void) {
  struct timespec now;
  clock_gettime(CLOCK_MONOTONIC, &now);
  return (uint64_t)now.tv_sec * US_PER_SECOND + now.tv_nsec / NS_PER_US;
}

static size_t ring_read(void *ring, char *data, size_t size) {
  if (!ring) {
    return 0;
  }
  if (data) {
    return jack_ringbuffer_read(ring, data, size);
  }
  jack_ringbuffer_read_advance(ring, size);
  return size;
}

static size_t ring_write(void *ring, const char *data, size_t size) {
  return jack_ringbuffer_write(ring, data, size);
}

static size_t ring_read_space(void *ring) {
  return ring ? jack_ringbuffer_read_space(ring) : 0;
}

static size_t ring_write_space(void *ring) {
  return jack_ringbuffer_write_space(ring);
}

static void stream_ready(void *unused) { (void)unused; }

int ob_stream_list(void) {
  struct ow_device *devices = NULL;
  size_t count = 0;
  if (ow_get_device_list(&devices, &count) != 0) {
    return -1;
  }
  for (size_t i = 0; i < count; i++) {
    printf("%s: %d capture channels (USB %u:%u)\n", devices[i].desc.name,
           devices[i].desc.outputs, devices[i].bus, devices[i].address);
  }
  free(devices);
  return (int)count;
}

int ob_stream_channels(ObStream *stream) {
  return stream ? stream->desc.outputs : 0;
}

const char *ob_stream_name(ObStream *stream) {
  return stream ? stream->desc.name : "";
}

const char *ob_stream_channel_name(ObStream *stream, int channel) {
  if (!stream || channel < 0 || channel >= stream->desc.outputs) {
    return "";
  }
  return stream->desc.output_tracks[channel].name;
}

ObStream *ob_stream_open(const char *name, int sample_rate, int frames) {
  if (!name || !*name || sample_rate <= 0 || frames <= 0) {
    fprintf(stderr, "Overwitch: initialize audio before opening a device\n");
    return NULL;
  }

  struct ow_device *devices = NULL;
  size_t count = 0;
  if (ow_get_device_list(&devices, &count) != 0) {
    fprintf(stderr, "Overwitch: cannot enumerate Overwitch devices\n");
    return NULL;
  }

  struct ow_device *device = NULL;
  for (size_t i = 0; i < count; i++) {
    if (strcmp(devices[i].desc.name, name) == 0) {
      device = &devices[i];
      break;
    }
  }
  if (!device) {
    fprintf(stderr, "Overwitch: %s not found; enable Overbridge USB mode\n", name);
    free(devices);
    return NULL;
  }
  if (device->desc.outputs <= 0 || device->desc.outputs > OB_MAX_TRACKS) {
    fprintf(stderr, "Overwitch: unsupported Overwitch track layout (%d channels)\n",
            device->desc.outputs);
    free(devices);
    return NULL;
  }

  ObStream *stream = calloc(1, sizeof(*stream));
  if (!stream) {
    free(devices);
    return NULL;
  }
  if (pthread_mutex_init(&stream->mutex, NULL) != 0) {
    free(devices);
    free(stream);
    return NULL;
  }
  stream->desc = device->desc;
  atomic_init(&stream->clock_ready, 0);
  stream->frames = frames;
  stream->sample_rate = sample_rate;
  // Overwitch takes ownership of one descriptor, not the discovery array.
  struct ow_device *owned = malloc(sizeof(*owned));
  if (!owned) {
    free(devices);
    ob_stream_free(stream);
    return NULL;
  }
  *owned = *device;
  free(devices);
  ow_err_t error = ow_resampler_init_from_device(
      &stream->resampler, owned, OW_DEFAULT_BLOCKS,
      OW_DEFAULT_XFR_TIMEOUT, SRC_SINC_FASTEST);
  if (error != OW_OK) {
    fprintf(stderr, "Overwitch: %s\n", ow_get_err_str(error));
    free(owned);
    ob_stream_free(stream);
    return NULL;
  }

  stream->context = (struct ow_context){
      .read_space = ring_read_space,
      .write_space = ring_write_space,
      .read = ring_read,
      .write = ring_write,
      .get_time = stream_time,
      .options = OW_ENGINE_OPTION_O2H_AUDIO,
      .o2h_audio = jack_ringbuffer_create(
          RING_FRAMES * stream->desc.outputs * sizeof(float))};
  if (!stream->context.o2h_audio) {
    ob_stream_free(stream);
    return NULL;
  }
  jack_ringbuffer_mlock(stream->context.o2h_audio);

  error = ow_resampler_start(stream->resampler, &stream->context,
                             sample_rate, frames);
  if (error != OW_OK) {
    fprintf(stderr, "Overwitch: %s\n", ow_get_err_str(error));
    ob_stream_free(stream);
    return NULL;
  }
  stream->state = STREAM_STARTED;
  // Install before the ready handshake releases the USB event thread.
  stream->clock_update = stream->context.dll_overbridge_update;
  pthread_mutex_lock(&streams_mutex);
  stream->next = streams;
  streams = stream;
  stream->context.dll_overbridge_update = clock_update;
  pthread_mutex_unlock(&streams_mutex);
  // Complete Overwitch's ready handshake even if no track is played yet.
  ow_resampler_compute_ratios(stream->resampler, stream_time(), 0,
                              stream_ready, NULL);
  struct ow_engine *engine = ow_resampler_get_engine(stream->resampler);
  while (ow_engine_get_status(engine) == OW_ENGINE_STATUS_STEADY) {
    sched_yield();
  }
  return stream;
}

int ob_stream_read(ObStream *stream, uint64_t time, float *samples) {
  if (!stream || !samples) {
    return -1;
  }
  // Closing waits for a reader; rendering never waits for closing.
  if (pthread_mutex_trylock(&stream->mutex) != 0) {
    return -1;
  }
  if (!stream->resampler) {
    pthread_mutex_unlock(&stream->mutex);
    return -1;
  }

  // The host DLL needs an actual USB clock sample, not just engine readiness.
  if (!atomic_load_explicit(&stream->clock_ready, memory_order_acquire)) {
    memset(samples, 0, stream->frames * stream->desc.outputs * sizeof(float));
    pthread_mutex_unlock(&stream->mutex);
    return 0;
  }

  uint64_t period = (uint64_t)stream->frames * US_PER_SECOND /
                    stream->sample_rate;
  int xrun = stream->last_time &&
      (time <= stream->last_time ||
       time - stream->last_time > period * XRUN_PERIODS);
  stream->last_time = time;
  int error = ow_resampler_compute_ratios(stream->resampler, time, xrun,
                                           stream_ready, NULL);
  // Reads advance Overwitch's host clock even while its DLL is tuning.
  if (!error) {
    error = ow_resampler_read_audio(stream->resampler);
  }
  if (!error && ow_resampler_get_status(stream->resampler) ==
                    OW_RESAMPLER_STATUS_RUN) {
    memcpy(samples, ow_resampler_get_o2h_audio_buffer(stream->resampler),
           stream->frames * stream->desc.outputs * sizeof(float));
    // Fade in after tuning so a live waveform cannot enter at full level.
    uint32_t fade_frames = stream->sample_rate * START_FADE_SECONDS;
    for (int frame = 0;
         frame < stream->frames && stream->fade_frame < fade_frames;
         frame++, stream->fade_frame++) {
      float gain = (float)stream->fade_frame / fade_frames;
      for (int channel = 0; channel < stream->desc.outputs; channel++) {
        samples[frame * stream->desc.outputs + channel] *= gain;
      }
    }
  } else {
    stream->fade_frame = 0;
    memset(samples, 0, stream->frames * stream->desc.outputs * sizeof(float));
  }
  pthread_mutex_unlock(&stream->mutex);
  return error ? -1 : 0;
}

ObStatus ob_stream_status(ObStream *stream) {
  if (!stream) {
    return OB_CLOSED;
  }
  pthread_mutex_lock(&stream->mutex);
  ObStatus result = OB_CLOSED;
  if (stream->resampler) {
    ow_resampler_status_t status = ow_resampler_get_status(stream->resampler);
    struct ow_engine *engine = ow_resampler_get_engine(stream->resampler);
    if (status < OW_RESAMPLER_STATUS_STOP ||
        ow_engine_get_status(engine) <= OW_ENGINE_STATUS_STOP) {
      result = OB_FAILED;
    } else if (status == OW_RESAMPLER_STATUS_RUN) {
      result = OB_RUNNING;
    } else if (status == OW_RESAMPLER_STATUS_RETUNE) {
      result = OB_RETUNING;
    } else {
      result = OB_TUNING;
    }
  }
  pthread_mutex_unlock(&stream->mutex);
  return result;
}

ObStatus ob_stream_wait(ObStream *stream) {
  const struct timespec poll_delay = {.tv_nsec = 50000000};
  for (;;) {
    ObStatus status = ob_stream_status(stream);
    if (status != OB_TUNING && status != OB_RETUNING) {
      return status;
    }
    nanosleep(&poll_delay, NULL);
  }
}

void ob_stream_close(ObStream *stream) {
  if (!stream) {
    return;
  }
  pthread_mutex_lock(&stream->mutex);
  if (stream->resampler) {
    if (stream->state == STREAM_STARTED) {
      ow_resampler_stop(stream->resampler);
      ow_resampler_wait(stream->resampler);
      stream->state = STREAM_IDLE;
    }
    unregister_stream(stream);
    ow_resampler_destroy(stream->resampler);
    stream->resampler = NULL;
  }
  if (stream->context.o2h_audio) {
    jack_ringbuffer_free(stream->context.o2h_audio);
    stream->context.o2h_audio = NULL;
  }
  pthread_mutex_unlock(&stream->mutex);
}

void ob_stream_free(ObStream *stream) {
  if (!stream) {
    return;
  }
  ob_stream_close(stream);
  pthread_mutex_destroy(&stream->mutex);
  free(stream);
}
