#include "./audio_routing.h"
#include "common.h"
#include <soundio/soundio.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

__attribute__((cold)) __attribute__((noreturn))
__attribute__((format(printf, 1, 2))) static void
panic(const char *format, ...) {
  va_list ap;
  va_start(ap, format);
  vfprintf(stderr, format, ap);
  fprintf(stderr, "\n");
  va_end(ap);
  abort();
}
void validate_in_layout(struct SoundIoDevice *device,
                        struct SoundIoChannelLayout *in_layout) {

  soundio_device_sort_channel_layouts(device);
  *in_layout = *soundio_best_matching_channel_layout(
      device->layouts, device->layout_count, device->layouts,
      device->layout_count);
}

int num_hardware_outputs = 2;
int output_channels[8] = {0, 1};
void validate_out_layout(struct SoundIoDevice *out_device,
                         struct SoundIoChannelLayout *_out_layout) {

  struct SoundIoChannelLayout *out_layout;

  // Check if requested output channels are valid
  for (int i = 0; i < 2; i++) {
    if (output_channels[i] >= out_device->current_layout.channel_count) {
      panic("Invalid output channel %d specified. Device only has %d channels "
            "(0-%d).",
            output_channels[i] + 1, out_device->current_layout.channel_count,
            out_device->current_layout.channel_count - 1);
    }
  }
  // Get the built-in stereo layout
  const struct SoundIoChannelLayout *stereo_layout =
      soundio_channel_layout_get_builtin(SoundIoChannelLayoutIdStereo);

  // soundio_device_sort_channel_layouts(out_device);
  // // Define a stereo channel layout (Front Left, Front Right)
  //
  // out_layout = soundio_best_matching_channel_layout(
  //     stereo_layout, 1, out_device->layouts, out_device->layout_count);
  //
  // if (!out_layout)
  //   panic("output channel layouts not compatible");

  // *_out_layout = *out_layout;
  *_out_layout = *stereo_layout;
}

void print_routing_setup(struct SoundIoOutStream *outstream) {

  fprintf(stderr, ANSI_COLOR_BLUE);

  fprintf(stderr, "Format: %s\n", soundio_format_string(outstream->format));
  fprintf(stderr, "Sample rate: %d Hz\n", outstream->sample_rate);
  fprintf(stderr, "Channel configuration:\n");
  fprintf(stderr, "  Inputs: mono, hardware channel indices start at 0\n");

  fprintf(stderr, "\n  Output channels: ");
  for (int i = 0; i < num_hardware_outputs; i++) {
    fprintf(stderr, "%d ", output_channels[i] + 1);
  }

  fprintf(stderr, "Press Ctrl+C to exit.\n");

  fprintf(stderr, ANSI_COLOR_RESET);
}
