#include <assert.h>
#include <pthread.h>
#include <sndfile.h>
#include <stdbool.h>
#include <unistd.h>

static int sample_rate = 8;
int ctx_sample_rate(void) { return sample_rate; }

static bool block_disk;
static bool writer_entered;
static bool fail_disk;
static pthread_mutex_t disk_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t disk_ready = PTHREAD_COND_INITIALIZER;

static sf_count_t test_history_write(SNDFILE *file, const float *samples,
                                      sf_count_t frames) {
  pthread_mutex_lock(&disk_mutex);
  writer_entered = true;
  pthread_cond_signal(&disk_ready);
  while (block_disk) {
    pthread_cond_wait(&disk_ready, &disk_mutex);
  }
  pthread_mutex_unlock(&disk_mutex);
  return fail_disk ? 0 : sf_writef_float(file, samples, frames);
}
#define sf_writef_float test_history_write
#include "../record_history.c"

static void feed(int first, int frames, double gain) {
  double samples[BUF_SIZE * LAYOUT];
  for (int offset = 0; offset < frames;) {
    int count = frames - offset;
    if (count > BUF_SIZE) {
      count = BUF_SIZE;
    }
    for (int i = 0; i < count; i++) {
      samples[i * LAYOUT] = (first + offset + i) * 0.001;
      samples[i * LAYOUT + 1] = -(first + offset + i) * 0.001;
    }
    record_history_write(samples, count, gain);
    offset += count;
  }
}

static void check_take(int first, int frames, double gain) {
  SF_INFO info = {0};
  SNDFILE *file = sf_open(history.path, SFM_READ, &info);
  assert(file && info.frames == frames && info.channels == LAYOUT);
  assert(info.samplerate == sample_rate);
  for (int i = 0; i < frames; i++) {
    double samples[LAYOUT];
    assert(sf_readf_double(file, samples, 1) == 1);
    assert(fabs(samples[0] - (first + i) * 0.001 * gain) < 1e-6);
    assert(fabs(samples[1] + (first + i) * 0.001 * gain) < 1e-6);
  }
  assert(sf_close(file) == 0);
  assert(unlink(history.path) == 0);
}

int main(void) {
  assert(!record_history_save());
  feed(0, 10, 1.);
  assert(history.samples == NULL);
  sample_rate = 0;
  assert(!record_history_on());
  sample_rate = 8;
  assert(record_history_on());
  assert(record_history_on());
  assert(!record_history_save());
  feed(0, 10, 0.25);
  assert(record_history_save());
  feed(10, 1, 0.25);
  assert(record_history_wait());
  check_take(0, 10, 0.25);

  // Wrap the ring and export exactly sixty seconds, oldest sample first.
  feed(11, 600, 0.25);
  assert(record_history_save());
  feed(611, 1, 0.25);
  assert(record_history_wait());
  check_take(611 - HISTORY_SECONDS * sample_rate,
             HISTORY_SECONDS * sample_rate, 0.25);

  // Frozen samples survive multiple wraps while disk I/O is stalled.
  block_disk = true;
  writer_entered = false;
  assert(record_history_save());
  feed(612, 1, 0.25);
  pthread_mutex_lock(&disk_mutex);
  while (!writer_entered) {
    pthread_cond_wait(&disk_ready, &disk_mutex);
  }
  pthread_mutex_unlock(&disk_mutex);
  assert(!record_history_save());
  feed(613, 2000, 0.25);
  pthread_mutex_lock(&disk_mutex);
  block_disk = false;
  pthread_cond_signal(&disk_ready);
  pthread_mutex_unlock(&disk_mutex);
  assert(record_history_wait());
  check_take(612 - HISTORY_SECONDS * sample_rate,
             HISTORY_SECONDS * sample_rate, 0.25);

  assert(record_history_save());
  feed(2613, 1, 0.25);
  assert(record_history_wait());
  check_take(2613 - HISTORY_SECONDS * sample_rate,
             HISTORY_SECONDS * sample_rate, 0.25);

  // Disabling completes an accepted export and releases optional storage.
  assert(record_history_save());
  assert(record_history_off());
  check_take(2614 - HISTORY_SECONDS * sample_rate,
             HISTORY_SECONDS * sample_rate, 0.25);
  assert(history.samples == NULL);
  feed(0, 10, 1.);
  assert(!record_history_save());

  assert(record_history_on());
  feed(0, 5, 1.);
  fail_disk = true;
  assert(record_history_save());
  feed(5, 1, 1.);
  assert(!record_history_wait());
  fail_disk = false;
  assert(unlink(history.path) == 0);
  assert(record_history_save());
  feed(6, 1, 1.);
  assert(record_history_wait());
  check_take(0, 6, 1.);
  assert(record_history_off());

  // Copy the whole chunk: its suffix may still hold the previous ring lap.
  assert(record_history_on());
  feed(0, 600, 1.);
  assert(record_history_save());
  feed(600, 1, 1.);
  assert(record_history_wait());
  check_take(120, 480, 1.);
  assert(record_history_save());
  feed(601, 1, 1.);
  assert(record_history_wait());
  check_take(121, 480, 1.);
  assert(record_history_off());
  return 0;
}
