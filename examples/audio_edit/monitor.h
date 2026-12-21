#pragma once

#include <algorithm>
#include <atomic>

extern "C" {
#include "../../libs/engine/node.h"
NodeRef multi_chan_inlet(int layout, double value);
NodeRef play_node(NodeRef node);
}

namespace {
namespace monitor {
// One producer (capture) and one reader (the engine's stereo node).
struct Pair {
  float left, right;
};
constexpr unsigned capacity = 4096;
Pair ring[capacity];
std::atomic<uint64_t> head{}, tail{}, discard{};
std::atomic<bool> enabled;
int source_rate;

void push(const float *samples, int frames, int channels) {
  auto write = head.load(std::memory_order_relaxed);
  auto free = capacity - (write - tail.load(std::memory_order_acquire));
  int count = std::min(frames, int(free));
  for (int i = 0; i < count; ++i) {
    ring[write++ % capacity] = {samples[0], samples[channels - 1]};
    samples += channels;
  }
  head.store(write, std::memory_order_release);
}

void render(void *raw, void *, void *, int frame, double spf) {
  double *out = static_cast<Node *>(raw)->output.buf + frame * LAYOUT;
  static double phase;
  if (!enabled.load(std::memory_order_acquire)) {
    phase = 0;
    out[0] = out[1] = 0;
    return;
  }
  auto read = tail.load(std::memory_order_relaxed);
  auto start = discard.load(std::memory_order_acquire);
  if (read < start) {
    read = start;
    phase = 0;
    tail.store(read, std::memory_order_release);
  }
  auto available = head.load(std::memory_order_acquire) - read;
  if (!available) {
    out[0] = out[1] = 0;
    return;
  }
  auto a = ring[read % capacity];
  auto b = available > 1 ? ring[(read + 1) % capacity] : a;
  out[0] = a.left + phase * (b.left - a.left);
  out[1] = a.right + phase * (b.right - a.right);

  // Only the monitor follows the engine rate. Takes stay at the capture rate.
  phase += source_rate * spf;
  auto consumed = uint64_t(phase);
  phase -= consumed;
  tail.store(read + std::min(consumed, available), std::memory_order_release);
}

bool start(int rate) {
  static Node *node;
  if (!node) {
    auto *voice = multi_chan_inlet(LAYOUT, 0.);
    if (!voice) {
      return false;
    }
    source_rate = rate;
    voice->frame_perform = render;
    node = play_node(voice);
  }
  return node && rate == source_rate;
}

void clear() {
  discard.store(head.load(std::memory_order_acquire), std::memory_order_release);
}
} // namespace monitor
} // namespace
