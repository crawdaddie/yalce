#include "record_history.h"
#include "common.h"
#include "ctx.h"
#include "../../lang/runtime/ylc_stdlib.h"
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <sndfile.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

enum { HISTORY_SECONDS = 60, HISTORY_BANKS = 2, HISTORY_PATH_CAP = 128,
       HISTORY_WAV_SUFFIX = 4, HISTORY_POLL_MS = 100 };
typedef enum { HISTORY_IDLE, HISTORY_REQUESTED, HISTORY_WRITING } HistoryState;

static struct {
  float *samples;
  unsigned char *banks;
  unsigned char *saved_banks;
  size_t slots;
  size_t capacity;
  uint64_t total;
  uint64_t saved_total;
  size_t saved_frames;
  int sample_rate;
  int wake[2];
  atomic_bool enabled;
  atomic_uint users;
  atomic_size_t available;
  atomic_int state;
  bool stopping;
  bool success;
  char path[HISTORY_PATH_CAP];
  pthread_t worker;
  pthread_mutex_t control;
  pthread_mutex_t mutex;
  pthread_cond_t done;
} history = {
    .success = true,
    .control = PTHREAD_MUTEX_INITIALIZER,
    .mutex = PTHREAD_MUTEX_INITIALIZER,
    .done = PTHREAD_COND_INITIALIZER,
};

static float *history_chunk(size_t slot, unsigned char bank) {
  return history.samples + (bank * history.slots + slot) * BUF_SIZE * LAYOUT;
}

static void history_wake(void) {
  const char wake = 1;
  (void)write(history.wake[1], &wake, sizeof(wake));
}

static void history_freeze(void) {
  memcpy(history.saved_banks, history.banks, history.slots);
  history.saved_total = history.total;
  history.saved_frames = atomic_load(&history.available);
  atomic_store(&history.state, HISTORY_WRITING);
  history_wake();
}

static bool history_export(char *path) {
  struct timespec now;
  clock_gettime(CLOCK_REALTIME, &now);
  snprintf(path, HISTORY_PATH_CAP, "/tmp/ylc-history-%lld-%09ld-XXXXXX.wav",
           (long long)now.tv_sec, now.tv_nsec);
  int fd = mkstemps(path, HISTORY_WAV_SUFFIX);
  if (fd < 0) {
    path[0] = '\0';
    return false;
  }

  SF_INFO info = {.samplerate = history.sample_rate, .channels = LAYOUT,
                  .format = SF_FORMAT_RF64 | SF_FORMAT_FLOAT};
  SNDFILE *file = sf_open_fd(fd, SFM_WRITE, &info, SF_TRUE);
  if (!file) {
    close(fd);
    unlink(path);
    path[0] = '\0';
    return false;
  }

  bool success = true;
  uint64_t cursor = history.saved_total - history.saved_frames;
  while (cursor < history.saved_total) {
    size_t slot = (cursor / BUF_SIZE) % history.slots;
    size_t offset = cursor % BUF_SIZE;
    size_t count = BUF_SIZE - offset;
    if (count > history.saved_total - cursor) {
      count = history.saved_total - cursor;
    }
    float *samples = history_chunk(slot, history.saved_banks[slot]);
    if (sf_writef_float(file, samples + offset * LAYOUT, count) != (sf_count_t)count) {
      success = false;
      break;
    }
    cursor += count;
  }
  return sf_close(file) == 0 && success;
}

static void *history_worker(void *unused) {
  (void)unused;
  for (;;) {
    if (atomic_load(&history.state) == HISTORY_WRITING) {
      char path[HISTORY_PATH_CAP] = {0};
      bool success = history_export(path);
      pthread_mutex_lock(&history.mutex);
      memcpy(history.path, path, sizeof(path));
      history.success = success;
      atomic_store(&history.state, HISTORY_IDLE);
      pthread_cond_broadcast(&history.done);
      pthread_mutex_unlock(&history.mutex);
    }

    pthread_mutex_lock(&history.mutex);
    bool stopping = history.stopping;
    pthread_mutex_unlock(&history.mutex);
    if (stopping && atomic_load(&history.state) == HISTORY_IDLE) {
      return NULL;
    }
    struct pollfd wake = {.fd = history.wake[0], .events = POLLIN};
    (void)poll(&wake, 1, HISTORY_POLL_MS);
    char bytes[64];
    while (read(history.wake[0], bytes, sizeof(bytes)) > 0) {}
  }
}

static void history_cleanup(void) { (void)record_history_off(); }

bool record_history_on(void) {
  pthread_mutex_lock(&history.control);
  if (atomic_load(&history.enabled)) {
    pthread_mutex_unlock(&history.control);
    return true;
  }
  int rate = ctx_sample_rate();
  if (rate <= 0) {
    pthread_mutex_unlock(&history.control);
    return false;
  }

  history.capacity = (size_t)rate * HISTORY_SECONDS;
  history.slots = (history.capacity + BUF_SIZE - 1) / BUF_SIZE;
  size_t count = history.slots * HISTORY_BANKS * BUF_SIZE * LAYOUT;
  history.samples = calloc(count, sizeof(float));
  history.banks = calloc(history.slots * HISTORY_BANKS, 1);
  if (!history.samples || !history.banks) {
    goto fail;
  }
  history.saved_banks = history.banks + history.slots;
  // Touch pages now so capture never faults in an untouched bank.
  volatile float *pages = history.samples;
  for (size_t i = 0; i < count; i++) {
    pages[i] = 0.f;
  }
  if (pipe(history.wake) != 0) {
    goto fail;
  }
  if (fcntl(history.wake[0], F_SETFL, O_NONBLOCK) < 0 ||
      fcntl(history.wake[1], F_SETFL, O_NONBLOCK) < 0) {
    goto fail_pipe;
  }
  pthread_mutex_lock(&history.mutex);
  history.sample_rate = rate;
  history.total = 0;
  history.stopping = false;
  history.success = true;
  history.path[0] = '\0';
  atomic_store(&history.available, 0);
  atomic_store(&history.state, HISTORY_IDLE);
  pthread_mutex_unlock(&history.mutex);
  if (pthread_create(&history.worker, NULL, history_worker, NULL) != 0) {
    goto fail_pipe;
  }
  static bool cleanup_registered;
  if (!cleanup_registered) {
    atexit(history_cleanup);
    cleanup_registered = true;
  }
  atomic_store(&history.enabled, true);
  pthread_mutex_unlock(&history.control);
  return true;

fail_pipe:
  close(history.wake[0]);
  close(history.wake[1]);
fail:
  free(history.samples);
  free(history.banks);
  history.samples = NULL;
  history.banks = NULL;
  pthread_mutex_unlock(&history.control);
  return false;
}

bool record_history_off(void) {
  pthread_mutex_lock(&history.control);
  if (!atomic_exchange(&history.enabled, false)) {
    pthread_mutex_unlock(&history.control);
    return true;
  }
  // Only the control thread waits; capture never takes a lock.
  while (atomic_load(&history.users)) {
    sched_yield();
  }
  if (atomic_load(&history.state) == HISTORY_REQUESTED) {
    history_freeze();
  }
  pthread_mutex_lock(&history.mutex);
  history.stopping = true;
  pthread_mutex_unlock(&history.mutex);
  history_wake();
  pthread_join(history.worker, NULL);
  close(history.wake[0]);
  close(history.wake[1]);
  free(history.samples);
  free(history.banks);
  history.samples = NULL;
  history.banks = NULL;
  atomic_store(&history.available, 0);
  bool success = history.success;
  pthread_mutex_unlock(&history.control);
  return success;
}

bool record_history_save(void) {
  pthread_mutex_lock(&history.control);
  pthread_mutex_lock(&history.mutex);
  bool ready = atomic_load(&history.enabled) &&
               atomic_load(&history.available) &&
               atomic_load(&history.state) == HISTORY_IDLE;
  if (ready) {
    history.success = true;
    history.path[0] = '\0';
    atomic_store(&history.state, HISTORY_REQUESTED);
  }
  pthread_mutex_unlock(&history.mutex);
  pthread_mutex_unlock(&history.control);
  return ready;
}

bool record_history_wait(void) {
  pthread_mutex_lock(&history.mutex);
  while (atomic_load(&history.state) != HISTORY_IDLE) {
    pthread_cond_wait(&history.done, &history.mutex);
  }
  bool success = history.success;
  pthread_mutex_unlock(&history.mutex);
  return success;
}

_String record_history_path(void) {
  pthread_mutex_lock(&history.mutex);
  size_t size = strlen(history.path);
  char *copy = ylc_string_alloc(size + 1);
  if (copy) {
    memcpy(copy, history.path, size + 1);
  }
  pthread_mutex_unlock(&history.mutex);
  return (_String){.size = copy ? size : 0, .chars = copy};
}

void record_history_write(const double *samples, int frames, double volume) {
  if (!samples || frames <= 0 || !atomic_load(&history.enabled)) {
    return;
  }
  atomic_fetch_add(&history.users, 1);
  if (!atomic_load(&history.enabled)) {
    atomic_fetch_sub(&history.users, 1);
    return;
  }
  if (atomic_load(&history.state) == HISTORY_REQUESTED) {
    history_freeze();
  }
  for (int first = 0; first < frames;) {
    size_t slot = (history.total / BUF_SIZE) % history.slots;
    size_t offset = history.total % BUF_SIZE;
    size_t count = BUF_SIZE - offset;
    if (count > (size_t)(frames - first)) {
      count = frames - first;
    }
    unsigned char bank = history.banks[slot];
    // Keep frozen chunks intact until the worker finishes reading them.
    if (atomic_load(&history.state) == HISTORY_WRITING &&
        bank == history.saved_banks[slot]) {
      bank = 1 - bank;
      memcpy(history_chunk(slot, bank), history_chunk(slot, 1 - bank),
             BUF_SIZE * LAYOUT * sizeof(float));
      history.banks[slot] = bank;
    }
    float *dest = history_chunk(slot, bank) + offset * LAYOUT;
    for (size_t i = 0; i < count * LAYOUT; i++) {
      dest[i] = samples[first * LAYOUT + i] * volume;
    }
    first += count;
    history.total += count;
  }
  atomic_store(&history.available,
               history.total < history.capacity ? history.total : history.capacity);
  atomic_fetch_sub(&history.users, 1);
}
