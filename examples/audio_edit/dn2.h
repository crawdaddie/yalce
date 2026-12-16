#pragma once

#include "capture.h"
#include <SDL3/SDL.h>
#include <cstring>

extern "C" {
#include <overwitch.h>
}

namespace {
namespace dn2 {
constexpr int stereo = 2;
constexpr int frames = OW_DEFAULT_BLOCKS * OB_FRAMES_PER_BLOCK;
ow_engine *engine;
ow_context context;
int channels, left;

ow_device *find() {
  ow_device *devices = nullptr;
  size_t count = 0;
  if (ow_get_device_list(&devices, &count)) {
    return nullptr;
  }
  for (size_t i = 0; i < count; ++i) {
    if (std::strcmp(devices[i].desc.name, "Digitone II") == 0) {
      // The engine owns and frees the allocation on successful init.
      devices[0] = devices[i];
      return devices;
    }
  }
  free(devices);
  return nullptr;
}

// Queue just one pair. File I/O stays on the editor thread.
size_t receive(void *, const char *data, size_t bytes) {
  const size_t stride = channels * sizeof(float);
  if (bytes % stride || bytes / stride > frames) {
    capture::failed = true;
    return 0;
  }
  float pair[frames * stereo];
  const float *samples = reinterpret_cast<const float *>(data);
  size_t count = 0;
  for (size_t i = 0; i < bytes / stride; ++i) {
    pair[count++] = samples[i * channels + left];
    pair[count++] = samples[i * channels + left + 1];
  }
  capture::write(pair, count / stereo, stereo);
  return bytes;
}

bool start(int first) {
  auto *device = find();
  if (!device) {
    return SDL_SetError("Digitone II unavailable");
  }
  channels = device->desc.outputs;
  left = first;
  if (left < 0 || left + stereo > channels || channels > OB_MAX_TRACKS) {
    free(device);
    return SDL_SetError("Invalid Digitone II channel pair");
  }
  auto err = ow_engine_init_from_device(&engine, device, OW_DEFAULT_BLOCKS,
                                        OW_DEFAULT_XFR_TIMEOUT);
  if (err) {
    free(device);
    engine = nullptr;
    return SDL_SetError("Digitone II - %s", ow_get_err_str(err));
  }

  context = {};
  context.options = OW_ENGINE_OPTION_O2H_AUDIO;
  context.o2h_audio = device;
  context.write = receive;
  context.write_space = [](void *) { return frames * OB_MAX_TRACKS * sizeof(float); };
  context.read_space = [](void *) { return size_t{0}; };
  err = ow_engine_start(engine, &context);
  if (err) {
    ow_engine_destroy(engine);
    engine = nullptr;
    return SDL_SetError("Digitone II - %s", ow_get_err_str(err));
  }
  return true;
}

bool healthy() {
  return ow_engine_get_status(engine) > OW_ENGINE_STATUS_STOP;
}

bool stop() {
  bool ok = healthy();
  ow_engine_stop(engine);
  ow_engine_wait(engine);
  ow_engine_destroy(engine);
  engine = nullptr;
  return ok;
}
} // namespace dn2
} // namespace
