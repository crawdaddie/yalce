/* Exercise real graph routing with deterministic USB samples. */
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include "overbridge.c"

enum { TEST_CHANNELS = 42, TEST_TRACKS = 16, STEREO_WIDTH = 2 };

struct ObStream {
  int channels;
  const char *name;
  int closed;
  int reads;
  int sample;
  ObStatus status;
};

static ObStream fake_stream = {
    .channels = TEST_CHANNELS, .name = "Digitone II", .status = OB_TUNING};
enum { TEST_MONO_CHANNELS = 12 };
static ObStream other_stream = {
    .channels = TEST_MONO_CHANNELS, .name = "Digitakt", .status = OB_TUNING};
static ObStream failed_stream = {.channels = 2, .name = "Failed", .status = OB_FAILED};
static int missing_device;
static int wait_calls;
enum { TEST_MIDI_DEVICE = 77, TEST_OFFSET = 480 };
static ObDevice *calibration_device;
static uint64_t note_ticks[CAL_HITS];
static int submitted_notes;
static int failed_note = -1;

int midi_note_at(int destination, int channel, double pitch, int velocity,
                 double duration, uint64_t tick) {
  assert(calibration_device && destination == TEST_MIDI_DEVICE);
  assert(channel == 15 && pitch == 60. && velocity == CAL_VELOCITY);
  assert(duration == CAL_GATE);
  if (submitted_notes == failed_note) {
    return -1;
  }
  note_ticks[submitted_notes++] = tick;
  if (submitted_notes != CAL_HITS) {
    return 0;
  }
  // Simulate the returning audio after all timestamped notes are submitted.
  Calibration *cal = &calibration_device->calibration;
  for (int frame = 0; frame < cal->frames; frame++) {
    uint64_t sample = cal->start + frame;
    float value = 0.f;
    for (int hit = 0; hit < CAL_HITS; hit++) {
      if (sample == note_ticks[hit] + TEST_OFFSET) {
        value = 0.5f;
      }
    }
    calibration_device->samples[0] = value;
    calibration_device->samples[1] = value;
    capture_calibration(calibration_device, sample);
  }
  return 0;
}

void __ylc_dup(void *ptr) { (void)ptr; }
int init_audio(void) { return 0; }

ObStream *ob_stream_open(const char *name, int sample_rate, int frames) {
  assert(sample_rate == 48000 && frames == BUF_SIZE);
  if (missing_device) {
    return NULL;
  }
  if (strcmp(name, "Digitone II") == 0) {
    return &fake_stream;
  }
  if (strcmp(name, "Failed") == 0) {
    return &failed_stream;
  }
  return strcmp(name, "Digitakt") == 0 ? &other_stream : NULL;
}

int ob_stream_read(ObStream *stream, uint64_t time, float *samples) {
  assert(time > 0);
  if (stream->closed) {
    return -1;
  }
  stream->reads++;
  stream->status = OB_RUNNING;
  for (int frame = 0; frame < BUF_SIZE; frame++) {
    for (int channel = 0; channel < stream->channels; channel++) {
      samples[frame * stream->channels + channel] = stream->sample + channel;
    }
    stream->sample++;
  }
  return 0;
}

int ob_stream_channels(ObStream *stream) { return stream->channels; }
const char *ob_stream_name(ObStream *stream) { return stream->name; }
const char *ob_stream_channel_name(ObStream *stream, int channel) {
  (void)stream;
  (void)channel;
  return "test channel";
}
void ob_stream_close(ObStream *stream) { stream->closed = 1; }
void ob_stream_free(ObStream *stream) { ob_stream_close(stream); }
ObStatus ob_stream_status(ObStream *stream) {
  return !stream || stream->closed ? OB_CLOSED : stream->status;
}
ObStatus ob_stream_wait(ObStream *stream) {
  if (ob_stream_status(stream) == OB_TUNING) {
    wait_calls++;
    int reads = stream->reads;
    // Simulate the audio callback while the control thread waits, before routing.
    user_ctx_callback(&ctx, get_current_sample(), BUF_SIZE, ctx.spf);
    assert(stream->reads > reads);
  }
  return ob_stream_status(stream);
}

static void check_pair(Node *node, int channel, int first, int frames) {
  assert(node->output.layout == STEREO_WIDTH);
  for (int frame = 0; frame < frames; frame++) {
    for (int side = 0; side < STEREO_WIDTH; side++) {
      assert(node->output.buf[frame * STEREO_WIDTH + side] ==
             first + frame + channel + side);
    }
  }
}

static void double_frame(void *raw, void *state, void *raw_inputs,
                           int frame, double spf) {
  (void)state;
  (void)spf;
  Node *node = raw;
  Node **inputs = raw_inputs;
  for (int side = 0; side < STEREO_WIDTH; side++) {
    int i = frame * STEREO_WIDTH + side;
    node->output.buf[i] = inputs[0]->output.buf[i] * 2.;
  }
}

static void test_calibration(void) {
  const int rate = 48000;
  int lead = (int)lround(rate * CAL_LEAD);
  int interval = (int)lround(rate * CAL_INTERVAL);
  Calibration cal = {.frames = lead + (CAL_HITS + 1) * interval};
  cal.samples = calloc(cal.frames, sizeof(*cal.samples));
  assert(cal.samples);
  for (int hit = 0; hit < CAL_HITS; hit++) {
    int offset = 476 + (hit % 3) * 4;
    cal.samples[lead + hit * interval + offset] = 0.5f;
  }
  assert(calibration_result(&cal, rate, lead, interval) == 480);
  cal.samples[lead + 476] = 0.f;
  assert(calibration_result(&cal, rate, lead, interval) == -1);
  cal.samples[lead + 476] = 1.f;
  assert(calibration_result(&cal, rate, lead, interval) == -1);
  cal.samples[lead + 476] = NAN;
  assert(calibration_result(&cal, rate, lead, interval) == -1);
  memset(cal.samples, 0, cal.frames * sizeof(*cal.samples));
  const int hardware_delay = 2100;
  int gate = (int)lround(rate * CAL_GATE);
  for (int hit = 0; hit < CAL_HITS; hit++) {
    int onset = lead + hit * interval + hardware_delay;
    for (int frame = 0; frame < gate; frame++) {
      cal.samples[onset + frame] = 0.5f * fabsf(sinf(2. * M_PI * 440. * frame / rate));
    }
  }
  assert(calibration_result(&cal, rate, lead, interval) == hardware_delay + 2);
  memset(cal.samples, 0, cal.frames * sizeof(*cal.samples));
  // A low decay tail must not hide the following square-wave attacks.
  for (int frame = lead + hardware_delay; frame < cal.frames; frame++) {
    cal.samples[frame] = 0.035f;
  }
  for (int hit = 0; hit < CAL_HITS; hit++) {
    cal.samples[lead + hit * interval + hardware_delay] = 0.5f;
  }
  assert(calibration_result(&cal, rate, lead, interval) == hardware_delay);
  free(cal.samples);

  float captured[3] = {0};
  float frame[2] = {-0.2f, 0.5f};
  ObDevice device = {.channels = 2, .samples = frame};
  device.calibration = (Calibration){
      .samples = captured, .frames = 3, .layout = 2, .start = 100};
  atomic_init(&device.calibration.state, CAL_RECORDING);
  atomic_init(&device.calibration.offset, -1);
  capture_calibration(&device, 99);
  assert(captured[0] == 0.f);
  capture_calibration(&device, 100);
  capture_calibration(&device, 101);
  capture_calibration(&device, 102);
  assert(captured[0] == 0.5f && captured[2] == 0.5f);
  assert(atomic_load(&device.calibration.state) == CAL_COMPLETE);
  atomic_store(&device.calibration.state, CAL_CANCEL);
  capture_calibration(&device, 103);
  assert(atomic_load(&device.calibration.state) == CAL_IDLE);
  assert(ob_latency_samples(&device) == -1);
  assert(ob_latency_samples(NULL) == -1);
  assert(ob_calibrate(NULL, 1, 0, 0, 2, 60.) == -1);
  assert(ob_calibrate(&device, 1, MIDI_CHANNELS, 0, 2, 60.) == -1);
  assert(ob_calibrate(&device, 1, 0, 1, 2, 60.) == -1);

  ObStream stream = {.channels = 2, .name = "Calibration", .status = OB_RUNNING};
  ObDevice instrument = {.stream = &stream, .channels = 2, .samples = frame};
  atomic_init(&instrument.calibration.state, CAL_IDLE);
  atomic_init(&instrument.calibration.offset, -1);
  calibration_device = &instrument;
  audio_clock_publish(0, audio_clock_now(), rate);
  assert(ob_calibrate(&instrument, TEST_MIDI_DEVICE, 15, 0, 2, 60.) == TEST_OFFSET);
  assert(ob_latency_samples(&instrument) == TEST_OFFSET);
  assert(submitted_notes == CAL_HITS);
  for (int hit = 1; hit < CAL_HITS; hit++) {
    assert(note_ticks[hit] - note_ticks[hit - 1] == (uint64_t)interval);
  }
  submitted_notes = 0;
  failed_note = 4;
  assert(ob_calibrate(&instrument, TEST_MIDI_DEVICE, 15, 0, 2, 60.) == -1);
  assert(ob_latency_samples(&instrument) == -1);
  assert(atomic_load(&instrument.calibration.state) == CAL_CANCEL);
  capture_calibration(&instrument, instrument.calibration.start);
  assert(atomic_load(&instrument.calibration.state) == CAL_IDLE);
  free(instrument.calibration.samples);
  calibration_device = NULL;
  audio_clock_invalidate();
}

int main(void) {
  test_calibration();
  init_ctx();
  ctx.sample_rate = 48000;
  ctx.spf = 1. / ctx.sample_rate;
  missing_device = 1;
  assert(ob_open("Digitone II") == NULL);
  missing_device = 0;
  ObDevice *device = ob_open("Digitone II");
  assert(device);
  assert(wait_calls == 1 && ob_status(device) == OB_RUNNING);
  const int first_sample = fake_stream.sample;
  const int first_reads = fake_stream.reads;
  for (int i = 0; i < BUF_SIZE * LAYOUT; i++) {
    assert(ctx.output_buf[i] == 0.);
  }
  assert(ob_level(device, 0) > 0.);
  assert(ob_level(NULL, 0) == 0.);
  assert(ob_level(device, -1) == 0.);
  assert(ob_level(device, TEST_CHANNELS) == 0.);
  assert(ob_stereo(NULL, 0) == NULL);
  assert(ob_stereo(device, -1) == NULL);
  assert(ob_open("Digitone II") == device);
  assert(ob_channels(device) == TEST_CHANNELS);
  assert(ob_channels(NULL) == 0);
  assert(ob_channel(device, -1) == NULL);
  assert(ob_channel(device, TEST_CHANNELS) == NULL);
  assert(ob_stereo(device, TEST_CHANNELS - 1) == NULL);
  Node *track0 = ob_stereo(device, STEREO_WIDTH);
  assert(ob_stereo(device, 2) == track0);
  Node *track15 = ob_stereo(device, TEST_TRACKS * STEREO_WIDTH);
  Node *main = ob_stereo(device, 0);
  ctx.graph.head = track0;
  track0->next = track15;
  track15->next = main;
  audio_engine_mark_dirty(&ctx);

  const int short_block = 37;
  audio_engine_render(&ctx, short_block, ctx.spf);
  check_pair(track0, STEREO_WIDTH, first_sample, short_block);
  check_pair(track15, TEST_TRACKS * STEREO_WIDTH, first_sample, short_block);
  check_pair(main, 0, first_sample, short_block);
  assert(fake_stream.reads == first_reads + 1);
  assert(ob_level(device, STEREO_WIDTH + 1) == first_sample + BUF_SIZE + STEREO_WIDTH);
  assert(ob_level(device, TEST_TRACKS * STEREO_WIDTH + 1) ==
         first_sample + BUF_SIZE + TEST_TRACKS * STEREO_WIDTH);

  // A partial host block must not discard or duplicate USB frames.
  audio_engine_render(&ctx, BUF_SIZE, ctx.spf);
  check_pair(track0, STEREO_WIDTH, first_sample + short_block, BUF_SIZE);
  check_pair(track15, TEST_TRACKS * STEREO_WIDTH, first_sample + short_block, BUF_SIZE);
  assert(fake_stream.reads == first_reads + 2);

  // Exercise the same routing calls as DN2.track0 ~> r, without audio hardware.
  ctx.graph.head = NULL;
  ctx.graph.tail = NULL;
  Node *effect = multi_chan_inlet(STEREO_WIDTH, 0.);
  effect->frame_perform = double_frame;
  node_connect_input(0, effect, multi_chan_inlet(STEREO_WIDTH, 0.));
  play_node(effect);
  play_into(effect, track0);
  user_ctx_callback(&ctx, 0, BUF_SIZE, ctx.spf);
  for (int frame = 0; frame < BUF_SIZE; frame++) {
    for (int side = 0; side < STEREO_WIDTH; side++) {
      assert(effect->output.buf[frame * STEREO_WIDTH + side] ==
             2. * (first_sample + short_block + BUF_SIZE + frame + STEREO_WIDTH + side));
    }
  }

  // A second model uses its own channel count and shared capture source.
  ObDevice *other = ob_open("Digitakt");
  assert(other && other != device && ob_open("Digitakt") == other);
  assert(wait_calls == 2 && ob_status(other) == OB_RUNNING);
  const int other_sample = other_stream.sample;
  const int other_reads = other_stream.reads;
  assert(ob_channels(other) == TEST_MONO_CHANNELS);
  Node *mono = ob_channel(other, 2);
  Node *stereo = ob_stereo(other, 0);
  assert(mono == ob_channel(other, 2));
  assert(mono->output.layout == 1);
  assert(ob_channel(other, TEST_MONO_CHANNELS - 1));
  assert(ob_channel(other, TEST_MONO_CHANNELS) == NULL);
  assert(ob_stereo(other, TEST_MONO_CHANNELS - 1) == NULL);
  ctx.graph.head = mono;
  mono->next = stereo;
  stereo->next = NULL;
  audio_engine_mark_dirty(&ctx);
  audio_engine_render(&ctx, BUF_SIZE, ctx.spf);
  assert(other_stream.reads == other_reads + 1);
  for (int frame = 0; frame < BUF_SIZE; frame++) {
    assert(mono->output.buf[frame] == other_sample + frame + 2);
    assert(stereo->output.buf[frame * 2] == other_sample + frame);
    assert(stereo->output.buf[frame * 2 + 1] == other_sample + frame + 1);
  }
  assert(ob_level(other, 2) == other_sample + BUF_SIZE + 1);
  assert(ob_level(other, TEST_MONO_CHANNELS) == 0.);
  assert(ob_status(other) == OB_RUNNING);
  ob_close(other);
  assert(ob_status(other) == OB_CLOSED);
  ctx.graph.head = track0;
  track0->next = NULL;
  audio_engine_mark_dirty(&ctx);

  ob_close(device);
  ob_close(device);
  ob_close(NULL);
  audio_engine_render(&ctx, BUF_SIZE, ctx.spf);
  audio_engine_render(&ctx, BUF_SIZE, ctx.spf);
  for (int i = 0; i < BUF_SIZE * STEREO_WIDTH; i++) {
    assert(track0->output.buf[i] == 0.);
  }
  assert(ob_level(device, STEREO_WIDTH) == 0.);
  assert(ob_open("Failed") == NULL);
  assert(failed_stream.closed);
  puts("Generic mono/stereo routing and shared capture passed");
}
