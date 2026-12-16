#pragma once

#include "capture.h"
#include <SDL3/SDL.h>

namespace {
namespace scarlett {
SoundIoInStream *stream;
int ports[2], channels;

SoundIoDevice *find(SoundIo *io) {
  if (!io || (io->current_backend == SoundIoBackendNone && soundio_connect(io))) {
    return nullptr;
  }
  soundio_flush_events(io);
  for (int i = 0; i < soundio_input_device_count(io); ++i) {
    auto *device = soundio_get_input_device(io, i);
    if (!device) {
      continue;
    }
    // JACK also lists playback monitors. Feeding them back would create a loop.
    if (!device->probe_error && SDL_strcasestr(device->name, "scarlett") &&
        !SDL_strcasestr(device->name, "monitor") &&
        !SDL_strcasestr(device->id, ".monitor")) {
      return device;
    }
    soundio_device_unref(device);
  }
  return nullptr;
}

void read(SoundIoInStream *in, int, int remaining) {
  while (remaining > 0) {
    SoundIoChannelArea *areas;
    int frames = remaining;
    if (soundio_instream_begin_read(in, &areas, &frames)) {
      capture::failed = true;
      return;
    }
    if (!frames) {
      return;
    }
    for (int offset = 0; offset < frames; offset += BUF_SIZE) {
      float samples[BUF_SIZE * LAYOUT];
      int count = std::min(frames - offset, BUF_SIZE);
      for (int i = 0; i < count; ++i) {
        for (int side = 0; side < channels; ++side) {
          auto &value = samples[i * channels + side];
          if (!areas) {
            value = 0;
            continue;
          }
          auto &area = areas[ports[side]];
          std::memcpy(&value, area.ptr + (offset + i) * area.step, sizeof(value));
        }
      }
      capture::write(samples, count, channels);
    }
    if (soundio_instream_end_read(in)) {
      capture::failed = true;
      return;
    }
    remaining -= frames;
  }
}

bool start(SoundIo *io, int rate, int first, int last) {
  auto *device = find(io);
  if (!device) {
    return SDL_SetError("Scarlett unavailable");
  }
  auto layout = device->current_layout;
  if (first < 0 || last < first || last >= layout.channel_count) {
    soundio_device_unref(device);
    return SDL_SetError("Scarlett channel unavailable");
  }
  stream = soundio_instream_create(device);
  soundio_device_unref(device);
  if (!stream) {
    return SDL_SetError("Cannot create Scarlett stream");
  }
  ports[0] = first;
  ports[1] = last;
  channels = first == last ? 1 : 2;
  stream->format = SoundIoFormatFloat32NE;
  stream->layout = layout;
  stream->sample_rate = rate;
  stream->software_latency = double(BUF_SIZE) / rate;
  stream->read_callback = read;
  stream->error_callback = [](SoundIoInStream *, int) { capture::failed = true; };
  stream->overflow_callback = [](SoundIoInStream *) { capture::failed = true; };
  int err = soundio_instream_open(stream);
  if (!err) {
    err = stream->layout_error;
  }
  if (!err) {
    err = soundio_instream_start(stream);
  }
  if (err) {
    soundio_instream_destroy(stream);
    stream = nullptr;
    return SDL_SetError("Scarlett - %s", soundio_strerror(err));
  }
  return true;
}

void stop() {
  soundio_instream_destroy(stream);
  stream = nullptr;
}
} // namespace scarlett
} // namespace
