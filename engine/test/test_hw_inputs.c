#include <assert.h>

#define soundio_instream_create fake_instream_create
#define soundio_instream_open fake_instream_open
#define soundio_instream_start fake_instream_start
#define soundio_instream_destroy fake_instream_destroy
#define soundio_instream_begin_read fake_begin_read
#define soundio_instream_end_read fake_end_read
#include "../audio_loop.c"
#include "../engine_core.c"

static int opens;
static int starts;
static int pending;
static struct SoundIoChannelArea *source;
static struct SoundIoInStream stream;

struct SoundIoInStream *fake_instream_create(struct SoundIoDevice *device) {
  stream.device = device;
  return &stream;
}

int fake_instream_open(struct SoundIoInStream *input) {
  opens++;
  return 0;
}

int fake_instream_start(struct SoundIoInStream *input) {
  starts++;
  return 0;
}

void fake_instream_destroy(struct SoundIoInStream *input) {}

int fake_begin_read(struct SoundIoInStream *input,
                    struct SoundIoChannelArea **areas, int *frames) {
  *frames = min_int(*frames, pending);
  pending -= *frames;
  *areas = source;
  return 0;
}

int fake_end_read(struct SoundIoInStream *input) { return 0; }

int main(void) {
  enum { CHANNELS = 2, FRAMES = 4 };
  enum SoundIoFormat formats[] = {SoundIoFormatFloat32NE};
  struct SoundIoDevice device = {.formats = formats, .format_count = 1};
  capture_io = soundio_create();
  assert(capture_io);
  capture_device = &device;
  capture_layout.channel_count = CHANNELS;
  capture_sample_rate = 48000;
  capture_latency = 0.006;

  // Invalid or unused inputs must not open capture or allocate channel buffers.
  assert(!request_hw_input(-1));
  assert(!request_hw_input(CHANNELS));
  read_inputs(FRAMES);
  assert(opens == 0 && starts == 0 && !atomic_load(&capture_ring));

  Node *node = hw_inlet(0);
  assert(node);
  Signal *left = request_hw_input(0);
  assert(node->output.layout == 1 && node->output.buf == left->buf);
  assert(left && left->layout == 1 && left->size == BUF_SIZE);
  assert(request_hw_input(0) == left);
  assert(opens == 1 && starts == 1);
  assert(!atomic_load(&captures[1]));

  float samples[FRAMES][CHANNELS] = {{0.25f, -0.25f}, {0.5f, -0.5f},
                                    {0.75f, -0.75f}, {1.f, -1.f}};
  struct SoundIoChannelArea areas[CHANNELS] = {
      {.ptr = (char *)&samples[0][0], .step = sizeof(samples[0])},
      {.ptr = (char *)&samples[0][1], .step = sizeof(samples[0])}};
  source = areas;
  pending = FRAMES;
  read_callback(&stream, 0, FRAMES);
  struct SoundIoRingBuffer *ring = atomic_load(&capture_ring);
  const InputFrame *first = (const InputFrame *)soundio_ring_buffer_read_ptr(ring);
  assert(first->channels == UINT64_C(1));

  // A new input must not read unwritten slots in previously captured frames.
  Signal *right = request_hw_input(1);
  assert(right && opens == 1 && starts == 1);
  read_inputs(FRAMES);
  for (int frame = 0; frame < FRAMES; frame++) {
    assert(left->buf[frame] == samples[frame][0]);
    assert(right->buf[frame] == 0.);
  }

  // Early capture termination and output underruns must not replay old audio.
  pending = FRAMES / 2;
  read_callback(&stream, 0, FRAMES);
  assert(pending == 0);
  assert(soundio_ring_buffer_fill_count(ring) ==
         (FRAMES / 2) * input_frame_bytes());
  read_inputs(FRAMES);
  for (int frame = 0; frame < FRAMES; frame++) {
    assert(left->buf[frame] == (frame < FRAMES / 2 ? samples[frame][0] : 0.));
    assert(right->buf[frame] == (frame < FRAMES / 2 ? samples[frame][1] : 0.));
  }

  // A hole followed by valid audio must preserve both positions.
  source = NULL;
  pending = 1;
  read_callback(&stream, 0, 1);
  source = areas;
  pending = 1;
  read_callback(&stream, 0, 1);
  read_inputs(FRAMES);
  assert(left->buf[0] == 0. && left->buf[1] == samples[0][0]);
  assert(right->buf[0] == 0. && right->buf[1] == samples[0][1]);

  double f64 = 0.25;
  int32_t s32 = INT32_MIN;
  int16_t s16 = INT16_MIN;
  assert(read_input_sample(SoundIoFormatFloat64NE, (char *)&f64) == f64);
  assert(read_input_sample(SoundIoFormatS32NE, (char *)&s32) == -1.);
  assert(read_input_sample(SoundIoFormatS16NE, (char *)&s16) == -1.);

  // Full capture buffers drop incoming frames without aborting.
  int capacity = soundio_ring_buffer_capacity(ring);
  int full_frames = capacity / input_frame_bytes();
  soundio_ring_buffer_advance_write_ptr(ring, full_frames * input_frame_bytes());
  pending = FRAMES;
  read_callback(&stream, 0, FRAMES);
  assert(soundio_ring_buffer_fill_count(ring) == full_frames * input_frame_bytes());

  soundio_ring_buffer_destroy(ring);
  soundio_destroy(capture_io);
  free(node);
  free(left);
  free(right);
  return 0;
}
