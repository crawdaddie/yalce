#pragma once

#include "monitor.h"
#include <cstring>
#include <soundio/soundio.h>

namespace {
namespace capture {
std::atomic<bool> failed;
std::atomic<SoundIoRingBuffer *> pending;

// Both devices publish native frames. Only the monitor may drop samples.
void write(const float *samples, int frames, int channels) {
  if (monitor::enabled.load(std::memory_order_relaxed)) {
    monitor::push(samples, frames, channels);
  }
  auto *queue = pending.load(std::memory_order_acquire);
  if (!queue) {
    return;
  }
  int bytes = frames * channels * sizeof(float);
  if (soundio_ring_buffer_free_count(queue) < bytes) {
    failed = true;
    return;
  }
  std::memcpy(soundio_ring_buffer_write_ptr(queue), samples, bytes);
  soundio_ring_buffer_advance_write_ptr(queue, bytes);
}
} // namespace capture
} // namespace
