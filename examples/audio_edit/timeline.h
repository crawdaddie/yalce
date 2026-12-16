#pragma once

#include <algorithm>
#include <cstdio>
#include <memory>
#include <sndfile.h>
#include <soxr.h>
#include <unistd.h>
#include <vector>

namespace {
using AudioFile = std::unique_ptr<SNDFILE, decltype(&sf_close)>;

// Convert only the take. Its original 48 kHz WAV stays available separately.
AudioFile resample(SNDFILE *source, SF_INFO &spec, int rate) {
  AudioFile result(nullptr, sf_close);
  std::unique_ptr<soxr, decltype(&soxr_delete)> converter(
      soxr_create(spec.samplerate, rate, spec.channels, nullptr, nullptr, nullptr, nullptr),
      soxr_delete);
  if (!converter) {
    return result;
  }

  FILE *temp = std::tmpfile();
  if (!temp) {
    return result;
  }
  int fd = dup(fileno(temp));
  fclose(temp);
  if (fd < 0) {
    return result;
  }
  SF_INFO out{};
  out.channels = spec.channels;
  out.samplerate = rate;
  out.format = SF_FORMAT_RAW | SF_FORMAT_FLOAT;
  result.reset(sf_open_fd(fd, SFM_RDWR, &out, SF_TRUE));
  if (!result) {
    close(fd);
    return result;
  }

  constexpr int chunk = 4096;
  float input[chunk * 2], output[chunk * 2];
  sf_count_t frames = 0, remaining = spec.frames;
  size_t used = 0, available = 0;
  // A null input drains the filter tail at EOF.
  for (;;) {
    if (used == available && remaining) {
      available = std::min<sf_count_t>(chunk, remaining);
      if (sf_readf_float(source, input, available) != sf_count_t(available)) {
        return {nullptr, sf_close};
      }
      remaining -= available;
      used = 0;
    }
    const float *data = used == available ? nullptr : input + used * spec.channels;
    size_t read = 0, written = 0;
    if (soxr_process(converter.get(), data, available - used, &read, output, chunk, &written) ||
        sf_writef_float(result.get(), output, written) != sf_count_t(written)) {
      return {nullptr, sf_close};
    }
    if (!data && !written) {
      break;
    }
    frames += written;
    used += read;
  }
  spec.frames = frames;
  spec.samplerate = rate;
  return result;
}

struct Timeline {
  struct Layer {
    AudioFile file;
    int start, end, channels;
    SF_INFO previous;
  };
  SF_INFO info{};
  std::vector<Layer> layers;

  void add(AudioFile file, const SF_INFO &spec, int start) {
    int end = start + int(spec.frames);
    layers.push_back({std::move(file), start, end, spec.channels, info});
    info.frames = std::max<sf_count_t>(info.frames, end);
    info.channels = std::max(info.channels, spec.channels);
    info.samplerate = spec.samplerate;
  }

  void undo() {
    info = layers.back().previous;
    layers.pop_back();
  }

  // Read only the newest layer covering each run of frames.
  template <typename Sample>
  bool read(int start, int count, Sample *out,
            sf_count_t (*read_frames)(SNDFILE *, Sample *, sf_count_t)) const {
    while (count > 0) {
      int end = start + count;
      auto layer = layers.rbegin();
      for (; layer != layers.rend(); ++layer) {
        if (layer->start > start) {
          end = std::min(end, layer->start);
        } else if (layer->end > start) {
          break;
        }
      }
      if (layer == layers.rend()) {
        return false;
      }
      auto *file = layer->file.get();
      int offset = start - layer->start;
      int n = std::min(end, layer->end) - start;
      if (sf_seek(file, offset, SEEK_SET) != offset || read_frames(file, out, n) != n) {
        return false;
      }
      if (layer->channels < info.channels) {
        for (int i = n - 1; i >= 0; --i) {
          out[2 * i + 1] = out[2 * i] = out[i];
        }
      }
      out += n * info.channels;
      start += n;
      count -= n;
    }
    return true;
  }
};
} // namespace
