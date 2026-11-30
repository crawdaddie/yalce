/* Overwitch advances its clock estimate when audio is read, including tuning. */
#include <assert.h>
#include <overwitch.h>
#include <string.h>
#include "stream.h"

enum {
  TEST_FRAMES = 4, TEST_RATE = 48000, TEST_PERIOD_US = 83,
  TEST_CHANNELS = 42, TEST_MONO_CHANNELS = 12
};
static int reads;
static ow_resampler_status_t fake_status = OW_RESAMPLER_STATUS_BOOT;
static int tuning_polls;
static float fake_samples[TEST_FRAMES * TEST_CHANNELS];
static uintptr_t list_address;
static struct ow_device *owned_device;
static int mono_channels = TEST_MONO_CHANNELS;
static int usb_updates;

static void fake_clock_update(void *dll, uint32_t frames, uint64_t time) {
  (void)dll;
  (void)frames;
  (void)time;
  usb_updates++;
}

static int fake_list(struct ow_device **devices, size_t *count) {
  *count = 2;
  *devices = calloc(*count, sizeof(**devices));
  strcpy((*devices)[0].desc.name, "Digitakt");
  (*devices)[0].desc.outputs = mono_channels;
  strcpy((*devices)[0].desc.output_tracks[0].name, "Main L");
  strcpy((*devices)[1].desc.name, "Digitone II");
  (*devices)[1].desc.outputs = TEST_CHANNELS;
  list_address = (uintptr_t)*devices;
  return 0;
}

static ow_err_t fake_init(struct ow_resampler **resampler,
                          struct ow_device *device, unsigned blocks,
                          unsigned timeout, unsigned quality) {
  (void)blocks;
  (void)timeout;
  (void)quality;
  owned_device = device;
  *resampler = (struct ow_resampler *)device;
  return OW_OK;
}

static ow_err_t fake_start(struct ow_resampler *resampler,
                           struct ow_context *context, uint32_t rate,
                           uint32_t frames) {
  (void)resampler;
  context->dll = (struct ow_dll *)resampler;
  context->dll_overbridge_update = fake_clock_update;
  (void)rate;
  (void)frames;
  return OW_OK;
}

static struct ow_engine *fake_engine(struct ow_resampler *resampler) {
  (void)resampler;
  return (struct ow_engine *)1;
}

static ow_engine_status_t fake_engine_status(struct ow_engine *engine) {
  (void)engine;
  return OW_ENGINE_STATUS_BOOT;
}

static void fake_noop(struct ow_resampler *resampler) { (void)resampler; }
static void fake_destroy(struct ow_resampler *resampler) {
  free(resampler);
}

static int fake_ratios(struct ow_resampler *resampler, uint64_t time, int xrun,
                       void (*callback)(void *), void *data) {
  (void)resampler;
  (void)time;
  (void)xrun;
  (void)callback;
  (void)data;
  return 0;
}

static int fake_read(struct ow_resampler *resampler) {
  (void)resampler;
  reads++;
  return 0;
}

static ow_resampler_status_t fake_get_status(struct ow_resampler *resampler) {
  (void)resampler;
  if (tuning_polls > 0 && --tuning_polls == 0) {
    fake_status = OW_RESAMPLER_STATUS_RUN;
  }
  return fake_status;
}

static float *buffer(struct ow_resampler *resampler) {
  (void)resampler;
  return fake_samples;
}

#define ow_resampler_compute_ratios fake_ratios
#define ow_resampler_read_audio fake_read
#define ow_resampler_get_status fake_get_status
#define ow_resampler_get_o2h_audio_buffer buffer
#define ow_get_device_list fake_list
#define ow_resampler_init_from_device fake_init
#define ow_resampler_start fake_start
#define ow_resampler_get_engine fake_engine
#define ow_engine_get_status fake_engine_status
#define ow_resampler_stop fake_noop
#define ow_resampler_wait fake_noop
#define ow_resampler_destroy fake_destroy
#include "stream.c"

int main(void) {
  ObStream stream = {
      .resampler = (struct ow_resampler *)1,
      .mutex = PTHREAD_MUTEX_INITIALIZER,
      .desc.outputs = TEST_CHANNELS,
      .frames = TEST_FRAMES,
      .sample_rate = TEST_RATE};
  atomic_init(&stream.clock_ready, 1);
  float samples[TEST_FRAMES * TEST_CHANNELS];
  for (int i = 0; i < TEST_FRAMES * TEST_CHANNELS; i++) {
    fake_samples[i] = 0.5f;
  }
  const ow_resampler_status_t phases[] = {
      OW_RESAMPLER_STATUS_BOOT, OW_RESAMPLER_STATUS_TUNE,
      OW_RESAMPLER_STATUS_RUN, OW_RESAMPLER_STATUS_RETUNE};
  for (size_t phase = 0; phase < sizeof(phases) / sizeof(*phases); phase++) {
    fake_status = phases[phase];
    assert(ob_stream_read(&stream, 1000 + phase * TEST_PERIOD_US, samples) == 0);
    assert(reads == (int)phase + 1);
    ObStatus expected = fake_status == OW_RESAMPLER_STATUS_RUN ? OB_RUNNING :
        fake_status == OW_RESAMPLER_STATUS_RETUNE ? OB_RETUNING : OB_TUNING;
    assert(ob_stream_status(&stream) == expected);
    for (int i = 0; i < TEST_FRAMES * TEST_CHANNELS; i++) {
      if (fake_status != OW_RESAMPLER_STATUS_RUN) {
        assert(samples[i] == 0.f);
      }
    }
    if (fake_status == OW_RESAMPLER_STATUS_RUN) {
      // A live waveform must enter from silence without a full-level step.
      assert(samples[0] == 0.f);
      assert(samples[TEST_CHANNELS] > 0.f);
      assert(samples[TEST_CHANNELS] < 0.01f);
    }
  }
  fake_status = OW_RESAMPLER_STATUS_RUN;
  float previous = 0.f;
  for (int block = 0; block < TEST_RATE / TEST_FRAMES; block++) {
    assert(ob_stream_read(&stream, 2000 + block * TEST_PERIOD_US, samples) == 0);
    for (int frame = 0; frame < TEST_FRAMES; frame++) {
      float sample = samples[frame * TEST_CHANNELS];
      assert(sample >= previous && sample - previous < 0.01f);
      for (int channel = 1; channel < TEST_CHANNELS; channel++) {
        assert(samples[frame * TEST_CHANNELS + channel] == sample);
      }
      previous = sample;
    }
  }
  assert(previous == 0.5f);
  assert(ob_stream_status(NULL) == OB_CLOSED);
  fake_status = OW_RESAMPLER_STATUS_ERROR;
  assert(ob_stream_status(&stream) == OB_FAILED);
  assert(ob_stream_wait(&stream) == OB_FAILED);
  assert(ob_stream_wait(NULL) == OB_CLOSED);
  fake_status = OW_RESAMPLER_STATUS_TUNE;
  tuning_polls = 2;
  assert(ob_stream_wait(&stream) == OB_RUNNING);
  assert(tuning_polls == 0);
  pthread_mutex_destroy(&stream.mutex);
  // Overwitch also clears the disabled host-to-device buffer while retuning.
  assert(ring_read_space(NULL) == 0);
  assert(ring_read(NULL, NULL, 0) == 0);
  ObStream *opened = ob_stream_open("Digitone II", TEST_RATE, TEST_FRAMES);
  assert(opened);
  // Overwitch owns its descriptor; freeing discovery must not invalidate it.
  assert((uintptr_t)owned_device != list_address);
  assert((uintptr_t)owned_device != list_address + sizeof(*owned_device));
  assert(ob_stream_channels(opened) == TEST_CHANNELS);
  assert(strcmp(ob_stream_name(opened), "Digitone II") == 0);
  // Starting capture before the first USB clock update must not enter SRC.
  int reads_before = reads;
  assert(ob_stream_read(opened, 1000, samples) == 0);
  assert(reads == reads_before);
  for (int i = 0; i < TEST_FRAMES * TEST_CHANNELS; i++) {
    assert(samples[i] == 0.f);
  }
  opened->context.dll_overbridge_update(opened->context.dll, TEST_FRAMES, 1000);
  assert(usb_updates == 1);
  assert(ob_stream_read(opened, 1000 + TEST_PERIOD_US, samples) == 0);
  assert(reads == reads_before + 1);
  ob_stream_free(opened);
  opened = ob_stream_open("Digitakt", TEST_RATE, TEST_FRAMES);
  assert(opened && ob_stream_channels(opened) == TEST_MONO_CHANNELS);
  opened->context.dll_overbridge_update(opened->context.dll, TEST_FRAMES, 1000);
  assert(strcmp(ob_stream_channel_name(opened, 0), "Main L") == 0);
  assert(strcmp(ob_stream_channel_name(opened, -1), "") == 0);
  assert(strcmp(ob_stream_channel_name(opened, TEST_MONO_CHANNELS), "") == 0);
  float mono_layout[TEST_FRAMES * TEST_MONO_CHANNELS + 1];
  const float sentinel = -123.f;
  mono_layout[TEST_FRAMES * TEST_MONO_CHANNELS] = sentinel;
  assert(ob_stream_read(opened, 1000, mono_layout) == 0);
  assert(mono_layout[TEST_FRAMES * TEST_MONO_CHANNELS] == sentinel);
  ob_stream_free(opened);
  assert(ob_stream_open("Missing", TEST_RATE, TEST_FRAMES) == NULL);
  assert(ob_stream_channels(NULL) == 0);
  assert(strcmp(ob_stream_channel_name(NULL, 0), "") == 0);
  // Readiness belongs to each stream; closing one must preserve the other.
  ObStream *first = ob_stream_open("Digitone II", TEST_RATE, TEST_FRAMES);
  ObStream *second = ob_stream_open("Digitakt", TEST_RATE, TEST_FRAMES);
  assert(first && second);
  first->context.dll_overbridge_update(first->context.dll, TEST_FRAMES, 1000);
  assert(atomic_load(&first->clock_ready));
  assert(!atomic_load(&second->clock_ready));
  ob_stream_free(first);
  second->context.dll_overbridge_update(second->context.dll, TEST_FRAMES, 1000);
  assert(atomic_load(&second->clock_ready));
  ob_stream_free(second);
  assert(streams == NULL);
  mono_channels = 0;
  assert(ob_stream_open("Digitakt", TEST_RATE, TEST_FRAMES) == NULL);
  mono_channels = OB_MAX_TRACKS + 1;
  assert(ob_stream_open("Digitakt", TEST_RATE, TEST_FRAMES) == NULL);
  puts("Generic layouts, descriptor ownership and resampler calibration passed");
}
