#include <ATen/Parallel.h>
#include <array>
#include <atomic>
#include <chrono>
#include <mutex>
#include <samplerate.h>
#include <thread>
#include <torch/script.h>

namespace {
constexpr int frames = 2048, channels = 2, controls = 4, capacity = frames * 8;
using Stereo = std::array<float, channels>;
using Params = std::array<float, controls>;
struct Input {
  float x;
  Params params;
};

// One producer and one consumer. The callback never waits for inference.
template <typename T> struct Ring {
  T data[capacity];
  std::atomic<unsigned> read{0}, write{0};
  bool push(T sample) {
    unsigned i = write.load(std::memory_order_relaxed);
    if (i - read.load(std::memory_order_acquire) == capacity) {
      return false;
    }
    data[i % capacity] = sample;
    write.store(i + 1, std::memory_order_release);
    return true;
  }
  unsigned available() const {
    return write.load(std::memory_order_acquire) -
           read.load(std::memory_order_relaxed);
  }
  bool pop(T &sample) {
    unsigned i = read.load(std::memory_order_relaxed);
    if (i == write.load(std::memory_order_acquire)) {
      return false;
    }
    sample = data[i % capacity];
    read.store(i + 1, std::memory_order_release);
    return true;
  }
};

struct Converter {
  std::unique_ptr<SRC_STATE, decltype(&src_delete)> state{nullptr, src_delete};
  double ratio;
  int width;
  std::vector<float> buffer;
  Converter(int from, int to, int width)
      : ratio(double(to) / from), width(width) {
    if (from <= 0 || to <= 0 || !src_is_valid_ratio(ratio)) {
      throw std::runtime_error("invalid sample rate");
    }
    if (from == to) {
      return;
    }
    int error = 0;
    state.reset(src_new(SRC_SINC_FASTEST, width, &error));
    if (!state) {
      throw std::runtime_error(src_strerror(error));
    }
  }
  const std::vector<float> &run(const float *input) {
    if (!state) {
      buffer.assign(input, input + frames * width);
      return buffer;
    }
    // Leave room for delayed samples from the previous block.
    buffer.resize((size_t(std::ceil(frames * ratio)) + frames) * width);
    SRC_DATA block{};
    block.src_ratio = ratio;
    block.data_in = input;
    block.input_frames = frames;
    block.data_out = buffer.data();
    block.output_frames = buffer.size() / width;
    int err = src_process(state.get(), &block);
    if (err || block.input_frames_used != frames) {
      throw std::runtime_error("sample conversion failed");
    }
    buffer.resize(block.output_frames_gen * width);
    return buffer;
  }
};

struct Stream {
  Ring<Input> input;
  Ring<Stereo> output;
  Stereo current{};
  bool playing = false;
  std::atomic<bool> stop{false};
  std::thread worker;
  torch::jit::Module model;
  bool sdk;
  int rate;
  int native;
  Stream(const char *path, int sr)
      : model(torch::jit::load(path, torch::kCPU)), rate(sr) {
    c10::InferenceMode guard;
    model.eval();
    sdk = model.find_method("set_daw_sample_rate_and_buffer_size").has_value();
    native = sr;
    if (sdk) {
      model.run_method("set_daw_sample_rate_and_buffer_size", sr, frames,
                       torch::IValue(), torch::IValue());
    } else {
      if (!model.find_method("encode") || !model.find_method("decode")) {
        throw std::runtime_error(
            "expected a cached RAVE or Neutone FX TorchScript export");
      }
      auto hz = model.attr("sampling_rate");
      native = hz.isTensor() ? hz.toTensor().item<int>() : hz.toInt();
    }
    worker = std::thread([this] { run(); });
  }
  ~Stream() {
    stop = true;
    if (worker.joinable()) {
      worker.join();
    }
  }
  torch::Tensor process(float *data, const Params &params) {
    auto x = torch::from_blob(data, {1, frames}, torch::kFloat);
    torch::Tensor y;
    if (sdk) {
      auto p = torch::tensor({params[0], params[1], params[2], params[3]})
                   .view({controls, 1})
                   .expand({controls, frames})
                   .contiguous();
      y = model.forward({x, p}).toTensor();
    } else {
      auto z = model.run_method("encode", x.unsqueeze(1)).toTensor();
      TORCH_CHECK(z.dim() == 3 && z.size(1) > 0, "invalid latent shape");
      if (params[0] > 0) {
        z = z + torch::randn_like(z) * params[0];
      }
      int index = std::min<int>(z.size(1) - 1, params[1] * z.size(1));
      z.select(1, index).mul_(2 * params[2]).add_(2 * params[3] - 1);
      y = model.run_method("decode", z).toTensor().squeeze(0);
    }
    TORCH_CHECK(y.dim() == 2 && y.size(1) == frames &&
                    (y.size(0) == 1 || y.size(0) == channels),
                "expected mono or stereo model output");
    return y.expand({channels, frames}).transpose(0, 1).contiguous();
  }
  void run() noexcept {
    try {
      c10::InferenceMode guard;
      at::set_num_threads(1);
      Converter down(rate, native, 1), up(native, rate, channels);
      std::vector<float> pending;
      float block[frames];
      int pos = 0;
      Input sample;
      while (!stop) {
        if (!input.pop(sample)) {
          std::this_thread::sleep_for(std::chrono::milliseconds(1));
          continue;
        }
        block[pos++] = sample.x;
        if (pos < frames) {
          continue;
        }
        pos = 0;
        auto &converted = down.run(block);
        pending.insert(pending.end(), converted.begin(), converted.end());
        while (pending.size() >= frames && !stop) {
          auto y = process(pending.data(), sample.params);
          auto &audio = up.run(y.data_ptr<float>());
          for (size_t i = 0; i < audio.size(); i += channels) {
            output.push({audio[i], audio[i + 1]});
          }
          pending.erase(pending.begin(), pending.begin() + frames);
        }
      }
    } catch (const std::exception &e) {
      fprintf(stderr, "RAVE inference: %s\n", e.what());
      stop = true;
    }
  }
};

constexpr int max_streams = 16;
std::array<std::unique_ptr<Stream>, max_streams> streams;
std::atomic<int> loaded{0};
std::mutex loading;
} // namespace
extern "C" double ylc_rave_load(const char *path, int rate) {
  std::lock_guard lock(loading);
  int index = loaded.load();
  if (!path || rate <= 0 || index >= max_streams) {
    return 0.;
  }
  try {
    streams[index] = std::make_unique<Stream>(path, rate);
    loaded.store(index + 1);
    return index + 1;
  } catch (const std::exception &e) {
    fprintf(stderr, "RAVE load: %s\n", e.what());
    return 0.;
  }
}
extern "C" double ylc_rave_kernel(void *, double spf, double handle,
                                  double chaos, double dimension, double scale,
                                  double offset, double x, double lane) {
  if (!(handle >= 1 && handle <= loaded.load()) || handle != int(handle)) {
    return 0.;
  }
  auto &s = *streams[int(handle) - 1];
  if (s.stop || std::abs(spf * s.rate - 1.) > 1e-5) {
    return 0.;
  }
  if (lane == 0.) {
    auto unit = [](double v) {
      return float(std::isfinite(v) ? std::clamp(v, 0., 1.) : 0.);
    };
    s.input.push(
        {float(x), {unit(chaos), unit(dimension), unit(scale), unit(offset)}});
    // Resampling and inference produce uneven bursts. Refill after an underrun.
    if (!s.playing && s.output.available() >= 2 * frames) {
      s.playing = true;
    }
    if (!s.playing || !s.output.pop(s.current)) {
      s.playing = false;
      s.current = {};
    }
  }
  float y = s.current[lane == 0. ? 0 : 1];
  return std::isfinite(y) ? y : 0.;
}
