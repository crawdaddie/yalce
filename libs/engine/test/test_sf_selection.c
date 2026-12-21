#include <assert.h>
#include <float.h>
#include <unistd.h>
#include "../engine_core.c"

int main(void) {
  enum { SAMPLE_RATE = 8, CHANNELS = 2, FRAMES = 16 };
  double data[FRAMES * CHANNELS];
  for (int i = 0; i < FRAMES * CHANNELS; i++) {
    data[i] = (double)i / (FRAMES * CHANNELS);
  }

  char filename[] = "/tmp/ylc-sf-selection-XXXXXX";
  int fd = mkstemp(filename);
  assert(fd >= 0);
  SF_INFO info = {.samplerate = SAMPLE_RATE,
                  .channels = CHANNELS,
                  .format = SF_FORMAT_WAV | SF_FORMAT_DOUBLE};
  SNDFILE *file = sf_open_fd(fd, SFM_WRITE, &info, SF_TRUE);
  assert(file);
  assert(sf_writef_double(file, data, FRAMES) == FRAMES);
  assert(sf_close(file) == 0);
  _String path = {.chars = filename, .size = strlen(filename)};

  // Compare every channel to catch seeks measured in samples instead of frames.
  SfBuffer *buffer = sf_ref_load_sel(path, 0.5, 1.25);
  assert(buffer && buffer->frames == 6 && buffer->view.frames == 6);
  assert(buffer->channels == CHANNELS && buffer->samplerate == SAMPLE_RATE);
  for (int i = 0; i < buffer->frames * CHANNELS; i++) {
    assert(buffer->view.data[i] == data[4 * CHANNELS + i]);
  }

  buffer = sf_ref_load_sel(path, 1.5, DBL_MAX);
  assert(buffer && buffer->frames == 4);
  assert(buffer->view.data[0] == data[12 * CHANNELS]);
  buffer = sf_ref_load_sel(path, 0.24, 0.49);
  assert(buffer && buffer->frames == 2);
  assert(buffer->view.data[0] == data[CHANNELS]);

  assert(!sf_ref_load_sel(path, -1, 1));
  assert(!sf_ref_load_sel(path, 1, 1));
  assert(!sf_ref_load_sel(path, 1, 0));
  assert(!sf_ref_load_sel(path, 2, 3));
  assert(!sf_ref_load_sel(path, 0.01, 0.02));
  assert(!sf_ref_load_sel(path, NAN, 1));
  assert(!sf_ref_load_sel(path, 0, INFINITY));
  assert(!sf_ref_load_sel(path, DBL_MAX, DBL_MAX));
  assert(unlink(filename) == 0);

  while (sf_buffers) {
    buffer = sf_buffers;
    sf_buffers = buffer->next;
    free(buffer->array);
    free(buffer);
  }
  return 0;
}
