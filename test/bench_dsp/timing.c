#include "libs/engine/engine_core.h"
#include "libs/engine/render_workers.h"
#include "libs/engine/audio_profile.h"
#include <assert.h>
#include <soundio/soundio.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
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
  render_workers_init();
  bench_ctx = get_audio_ctx();
  bench_ctx->sample_rate = RATE;
  bench_ctx->spf = 1. / RATE;
  bench_ctx->output_buf = dac;
}

static Node *mix;
static int block_size = BUF_SIZE;
static int rebuild;
static Node *churn_voice;

static void sum_voices(void *raw, void *state, void *inputs, int begin,
                       int end, double spf) {
  Node *bus = raw;
  memset(bus->output.buf, 0, end * sizeof(double));
  for (Node *v = bus->mix_head; v; v = v->mix_next) {
    for (int i = begin; i < end; i++) {
      bus->output.buf[i] += v->output.buf[i];
    }
  }
}

void add_voice(Node *voice, Node *stage) {
  const char *shape = getenv("SHAPE");
  if (!shape || !strcmp(shape, "flat")) {
    audio_ctx_add(voice);
  } else if (!strcmp(shape, "branches")) {
    node_connect_input(0, stage, voice);
    audio_ctx_add(stage);
  } else if (!strcmp(shape, "tail") || !strcmp(shape, "fanin")) {
    bool tail = !strcmp(shape, "tail");
    if (!mix) {
      mix = const_sig(0.);
      assert(mix);
      mix->block_perform = sum_voices;
      mix->worker_safe = true;
      if (tail) {
        node_connect_input(0, stage, mix);
      }
      audio_ctx_add(tail ? stage : mix);
    }
    if (!tail) {
      node_connect_input(0, stage, voice);
      voice = stage;
    }
    voice->mix_next = mix->mix_head;
    mix->mix_head = voice;
  } else {
    fprintf(stderr, "SHAPE must be flat, branches, fanin or tail\n");
    exit(EXIT_FAILURE);
  }
}

static void render(int frames) {
  // Toggle one complete branch without allocating during measurement.
  if (churn_voice) {
    Node **head = mix ? &mix->mix_head : &bench_ctx->graph.head;
    Node *next = mix ? churn_voice->mix_next : churn_voice->next;
    *head = *head == churn_voice ? next : churn_voice;
  }
  if (rebuild) {
    audio_engine_mark_dirty(bench_ctx);
  }
  AudioProfileSample sample;
  audio_profile_begin(&sample);
  long start = now();
  user_ctx_callback(bench_ctx, tick, frames, bench_ctx->spf);
  long elapsed = now() - start;
  audio_profile_end(frames, bench_ctx->spf);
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
    for (int i = 0; i < n; i += block_size) {
      render(n - i < block_size ? n - i : block_size);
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
  const char *frames = getenv("FRAMES");
  if (frames) {
    char *end;
    long n = strtol(frames, &end, 10);
    if (*end || n < 1 || n > BUF_SIZE) {
      fprintf(stderr, "FRAMES must be 1..%d\n", BUF_SIZE);
      exit(EXIT_FAILURE);
    }
    block_size = n;
  }
  const char *mode = getenv("REBUILD");
  if (mode && !strcmp(mode, "churn")) {
    churn_voice = mix ? mix->mix_head : bench_ctx->graph.head;
    if (!churn_voice || !(mix ? churn_voice->mix_next : churn_voice->next)) {
      fprintf(stderr, "REBUILD=churn requires at least two voices\n");
      exit(EXIT_FAILURE);
    }
  }
  rebuild = churn_voice || (mode && !strcmp(mode, "1"));
  for (int i = 0; i < WARMUP; i++) {
    render(block_size);
  }
  count = misses = 0;
  audio_profile_init();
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
      render(block_size);
      for (int j = 0; j < block_size * LAYOUT; j++) {
        uint64_t x;
        memcpy(&x, dac + j, sizeof x);
        hash = (hash ^ x) * 1099511628211ULL;
      }
    }
    assert(hash);
  }
  int full = 0;
  for (int i = 0; i < count; i++) {
    if (sizes[i] == block_size) {
      times[full++] = times[i];
    }
  }
  assert(full && count < MAX_BLOCKS);
  qsort(times, full, sizeof(long), cmp);
  struct rusage usage;
  getrusage(RUSAGE_SELF, &usage);
  long cpu_ns = (usage.ru_utime.tv_sec + usage.ru_stime.tv_sec) * NS_PER_SEC +
               (usage.ru_utime.tv_usec + usage.ru_stime.tv_usec) * 1000;
  printf("frames=%d ops=%d blocks=%d full=%d median_ns=%ld p999_ns=%ld max_ns=%ld "
         "misses=%d underflows=%d cpu_ns=%ld hash=%lx\n",
         block_size, bench_ctx->render_plan.len, count, full, times[full / 2],
         times[full * 999 / 1000], times[full - 1], misses, underruns, cpu_ns,
         hash);
  fflush(stdout);
}
