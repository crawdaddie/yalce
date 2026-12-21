#include "libs/engine/engine_core.h"
#include <assert.h>
#include <soundio/soundio.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

enum { RATE = 48000, MAX_BLOCKS = 100000, WARMUP = 32, OFFLINE = 2048 };
static const long NS_PER_SEC = 1000000000L;

static Ctx *bench_ctx;
static double dac[BUF_SIZE * LAYOUT];
static long times[MAX_BLOCKS];
static int sizes[MAX_BLOCKS], count, misses;
static uint64_t tick;
static _Atomic int underruns;
static void check_audio(int error) {
  if (error) {
    fprintf(stderr, "%s\n", soundio_strerror(error));
    exit(EXIT_FAILURE);
  }
}

static long now(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return t.tv_sec * NS_PER_SEC + t.tv_nsec;
}

void setup(void) {
  init_ctx();
  bench_ctx = get_audio_ctx();
  bench_ctx->sample_rate = RATE;
  bench_ctx->spf = 1. / RATE;
  bench_ctx->output_buf = dac;
}

void add_voice(Node *n) {
  n->write_to_output = true;
  audio_ctx_add(n);
}

static void render(int frames) {
  long start = now();
  user_ctx_callback(bench_ctx, tick, frames, bench_ctx->spf);
  long elapsed = now() - start;
  tick += frames;
  if (count < MAX_BLOCKS) {
    times[count] = elapsed;
    sizes[count++] = frames;
    if (elapsed * RATE > NS_PER_SEC * frames) {
      misses++;
    }
  }
}

static void under(struct SoundIoOutStream *s) { underruns++; }

// Time the engine only. Feed silence to the device.
static void write_cb(struct SoundIoOutStream *s, int min, int max) {
  while (max > 0) {
    struct SoundIoChannelArea *areas;
    int n = max;
    check_audio(soundio_outstream_begin_write(s, &areas, &n));
    if (!n) {
      return;
    }
    for (int i = 0; i < n; i += BUF_SIZE) {
      render(n - i < BUF_SIZE ? n - i : BUF_SIZE);
    }
    for (int i = 0; i < n; i++) {
      for (int j = 0; j < 2; j++) {
        memset(areas[j].ptr + i * areas[j].step, 0, sizeof(float));
      }
    }
    int err = soundio_outstream_end_write(s);
    if (err == SoundIoErrorUnderflow) {
      underruns++;
      return;
    }
    check_audio(err);
    max -= n;
  }
}

// Sort after playback to keep allocation off the audio thread.
static int cmp(const void *a, const void *b) {
  long x = *(const long *)a, y = *(const long *)b;
  return (x > y) - (x < y);
}

void run(void) {
  for (int i = 0; i < WARMUP; i++) {
    render(BUF_SIZE);
  }
  count = misses = 0;
  uint64_t hash = 0;
  const char *live = getenv("LIVE");
  if (live) {
    char *end;
    long seconds = strtol(live, &end, 10);
    if (*end || seconds < 1 || seconds > 300) {
      fprintf(stderr, "LIVE must be 1–300 seconds\n");
      exit(EXIT_FAILURE);
    }
    struct SoundIo *io = soundio_create();
    assert(io);
    check_audio(soundio_connect_backend(io, SoundIoBackendPulseAudio));
    soundio_flush_events(io);
    struct SoundIoDevice *dev =
        soundio_get_output_device(io, soundio_default_output_device_index(io));
    assert(dev);
    struct SoundIoOutStream *s = soundio_outstream_create(dev);
    assert(s);
    s->format = SoundIoFormatFloat32NE;
    s->sample_rate = RATE;
    s->layout = *soundio_channel_layout_get_default(2);
    s->software_latency = .006;
    s->write_callback = write_cb;
    s->underflow_callback = under;
    check_audio(soundio_outstream_open(s));
    check_audio(soundio_outstream_start(s));
    sleep(seconds);
    soundio_outstream_destroy(s);
    soundio_device_unref(dev);
    soundio_destroy(io);
  } else {
    for (int i = 0; i < OFFLINE; i++) {
      render(BUF_SIZE);
      for (int j = 0; j < BUF_SIZE * LAYOUT; j++) {
        uint64_t x;
        memcpy(&x, dac + j, sizeof x);
        hash = (hash ^ x) * 1099511628211ULL;
      }
    }
    assert(hash);
  }
  int full = 0;
  for (int i = 0; i < count; i++) {
    if (sizes[i] == BUF_SIZE) {
      times[full++] = times[i];
    }
  }
  assert(full && count < MAX_BLOCKS);
  qsort(times, full, sizeof(long), cmp);
  printf("ops=%d blocks=%d full=%d median_ns=%ld p999_ns=%ld max_ns=%ld "
         "misses=%d underflows=%d hash=%lx\n",
         bench_ctx->render_plan.len, count, full, times[full / 2],
         times[full * 999 / 1000], times[full - 1], misses, underruns, hash);
  fflush(stdout);
}
