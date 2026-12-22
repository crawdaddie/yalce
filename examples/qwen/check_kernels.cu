#include "qwen_kernels.cuh"
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <vector>

static constexpr int threads = 128;
static constexpr int warp_size = 32;
static constexpr float epsilon = 1e-6f;
static constexpr float theta = 1000000.0f;
static constexpr double abs_tol = 2e-4;
static constexpr double rel_tol = 2e-4;

static void check(cudaError_t status) {
  if (status != cudaSuccess) {
    std::fprintf(stderr, "%s\n", cudaGetErrorString(status));
    std::exit(EXIT_FAILURE);
  }
}

// RAII keeps test allocations scoped, including optional bias buffers.
template <typename T> class Buffer {
  T *pointer;
public:
  explicit Buffer(const std::vector<T> &host) {
    check(cudaMalloc(&pointer, host.size() * sizeof(T)));
    check(cudaMemcpy(pointer, host.data(), host.size() * sizeof(T),
                     cudaMemcpyHostToDevice));
  }
  ~Buffer() { cudaFree(pointer); }
  Buffer(const Buffer &) = delete;
  Buffer &operator=(const Buffer &) = delete;
  T *data() { return pointer; }
  void read(std::vector<T> &host) {
    check(cudaGetLastError());
    check(cudaDeviceSynchronize());
    check(cudaMemcpy(host.data(), pointer, host.size() * sizeof(T),
                     cudaMemcpyDeviceToHost));
  }
};

static void compare(const char *name, const std::vector<float> &actual,
                    const std::vector<double> &expected) {
  double maximum = 0;
  for (size_t i = 0; i < actual.size(); ++i) {
    double error = std::abs(actual[i] - expected[i]);
    maximum = std::fmax(maximum, error);
    if (!std::isfinite(actual[i]) ||
        error > abs_tol + rel_tol * std::abs(expected[i])) {
      std::fprintf(stderr, "%s[%zu]: %.9g != %.9g\n",
                   name, i, actual[i], expected[i]);
      std::exit(EXIT_FAILURE);
    }
  }
  std::printf("%s: %zu values, max error %.3g\n", name, actual.size(), maximum);
}

static void check_norm(int rows, int hidden) {
  std::vector<float> input(rows * hidden), actual(input.size());
  std::vector<__nv_bfloat16> weight(hidden), packed(input.size());
  std::vector<double> expected(input.size());
  for (int i = 0; i < hidden; ++i) {
    weight[i] = __float2bfloat16(0.5f + (i % 7) / 8.0f);
  }
  for (size_t i = 0; i < input.size(); ++i) {
    // Include a zero row to exercise epsilon and signed, nonuniform rows.
    packed[i] = __float2bfloat16(i < size_t(hidden) ? 0 :
                                (int(i % 23) - 11) / 8.0f);
    input[i] = __bfloat162float(packed[i]);
    expected[i] = input[i];
  }
  Buffer<__nv_bfloat16> source(packed), weights(weight);
  Buffer<float> output(actual);
  bf16_to_float<<<(input.size() + threads - 1) / threads, threads>>>(
      source.data(), output.data(), input.size());
  output.read(actual);
  compare("BF16 conversion", actual, expected);

  for (int row = 0; row < rows; ++row) {
    double squares = 0;
    for (int col = 0; col < hidden; ++col) {
      double x = input[row * hidden + col];
      squares += x * x;
    }
    for (int col = 0; col < hidden; ++col) {
      expected[row * hidden + col] = input[row * hidden + col] *
          __bfloat162float(weight[col]) / std::sqrt(squares / hidden + epsilon);
    }
  }
  Buffer<float> values(input);
  rms_norm<<<(rows * warp_size + threads - 1) / threads, threads>>>(
      values.data(), weights.data(), output.data(), rows, hidden, epsilon);
  output.read(actual);
  compare("RMSNorm", actual, expected);
}

enum class Bias { absent, present };
static void check_linear(int rows, int inputs, int outputs, Bias mode) {
  std::vector<float> input(rows * inputs), actual(rows * outputs);
  std::vector<__nv_bfloat16> weight(inputs * outputs), bias(outputs);
  std::vector<double> expected(actual.size());
  for (size_t i = 0; i < input.size(); ++i) {
    input[i] = std::sin(float(i)) / 8;
  }
  for (size_t i = 0; i < weight.size(); ++i) {
    weight[i] = __float2bfloat16(std::cos(float(i)) / 8);
  }
  for (int i = 0; i < outputs; ++i) {
    bias[i] = __float2bfloat16(i % 5 / 8.0f);
  }
  for (int row = 0; row < rows; ++row) {
    for (int col = 0; col < outputs; ++col) {
      double sum = mode == Bias::present ? __bfloat162float(bias[col]) : 0;
      for (int k = 0; k < inputs; ++k) {
        sum += double(input[row * inputs + k]) *
               __bfloat162float(weight[col * inputs + k]);
      }
      expected[row * outputs + col] = sum;
    }
  }
  Buffer<float> values(input), output(actual);
  Buffer<__nv_bfloat16> weights(weight), biases(bias);
  dim3 grid((outputs * warp_size + threads - 1) / threads, rows);
  linear<<<grid, threads>>>(values.data(), weights.data(),
      mode == Bias::present ? biases.data() : nullptr, output.data(),
      rows, inputs, outputs);
  output.read(actual);
  compare("linear", actual, expected);
}

static void check_rope(int heads, int width) {
  constexpr int offset = 511;
  constexpr int tokens = 3;
  int count = tokens * heads * width;
  std::vector<float> input(count), actual(count);
  std::vector<double> expected(count);
  for (int i = 0; i < count; ++i) {
    input[i] = std::sin(float(i));
  }
  for (int token = 0; token < tokens; ++token) {
    for (int head = 0; head < heads; ++head) {
      int base = (token * heads + head) * width;
      for (int col = 0; col < width; ++col) {
        int coordinate = col % (width / 2);
        double angle = (offset + token) / std::pow(double(theta),
                                                    2.0 * coordinate / width);
        int partner = (col + width / 2) % width;
        double rotated = input[base + partner] * (col < width / 2 ? -1 : 1);
        expected[base + col] = input[base + col] * std::cos(angle) +
                               rotated * std::sin(angle);
      }
    }
  }
  Buffer<float> values(input);
  rope<<<(count / 2 + threads - 1) / threads, threads>>>(
      values.data(), offset, tokens, heads, width, theta);
  values.read(actual);
  compare("RoPE", actual, expected);
}

static void check_attention(int tokens, int heads, int kv_heads, int width, float scale) {
  std::vector<float> q(tokens * heads * width), k(tokens * kv_heads * width), v(k.size());
  std::vector<float> probabilities(heads * tokens * tokens), actual(q.size());
  std::vector<double> expected_scores(probabilities.size()), expected(q.size());
  for (size_t i = 0; i < q.size(); ++i) {
    q[i] = std::sin(float(i)) * scale;
  }
  for (size_t i = 0; i < k.size(); ++i) {
    k[i] = std::cos(float(i)) * scale;
    v[i] = std::sin(float(i) / 3);
  }
  for (int head = 0; head < heads; ++head) {
    int kv_head = head / (heads / kv_heads);
    for (int row = 0; row < tokens; ++row) {
      int base = (head * tokens + row) * tokens;
      double maximum = -INFINITY;
      for (int key = 0; key <= row; ++key) {
        double sum = 0;
        for (int d = 0; d < width; ++d) {
          sum += double(q[(row * heads + head) * width + d]) *
                 k[(key * kv_heads + kv_head) * width + d];
        }
        expected_scores[base + key] = sum / std::sqrt(double(width));
        maximum = std::fmax(maximum, expected_scores[base + key]);
      }
      double sum = 0;
      for (int key = 0; key <= row; ++key) {
        expected_scores[base + key] = std::exp(expected_scores[base + key] - maximum);
        sum += expected_scores[base + key];
      }
      for (int key = 0; key <= row; ++key) {
        expected_scores[base + key] /= sum;
      }
      for (int d = 0; d < width; ++d) {
        for (int key = 0; key <= row; ++key) {
          expected[(row * heads + head) * width + d] +=
              expected_scores[base + key] * v[(key * kv_heads + kv_head) * width + d];
        }
      }
    }
  }
  Buffer<float> queries(q), keys(k), values(v), scores(probabilities), output(actual);
  attention_scores<<<(probabilities.size() + threads - 1) / threads, threads>>>(
      queries.data(), keys.data(), scores.data(), tokens, tokens, heads, kv_heads, width);
  softmax<<<(heads * tokens + threads - 1) / threads, threads>>>(
      scores.data(), heads * tokens, tokens);
  scores.read(probabilities);
  compare("causal softmax", probabilities, expected_scores);
  attention_values<<<(actual.size() + threads - 1) / threads, threads>>>(
      scores.data(), values.data(), output.data(), tokens, tokens, heads, kv_heads, width);
  output.read(actual);
  compare("grouped attention", actual, expected);

  // Decoding one query against cached K/V must reproduce the last row.
  int row = heads * width;
  int last = (tokens - 1) * row;
  attention_scores<<<(heads * tokens + threads - 1) / threads, threads>>>(
      queries.data() + last, keys.data(), scores.data(), 1, tokens, heads, kv_heads, width);
  softmax<<<(heads + threads - 1) / threads, threads>>>(scores.data(), heads, tokens);
  attention_values<<<(row + threads - 1) / threads, threads>>>(
      scores.data(), values.data(), output.data(), 1, tokens, heads, kv_heads, width);
  output.read(actual);
  actual.resize(row);
  compare("cached attention", actual, {expected.begin() + last, expected.end()});
}

static void check_pointwise() {
  constexpr int count = 257;
  std::vector<float> gate(count), up(count), actual(count);
  std::vector<double> expected(count);
  for (int i = 0; i < count; ++i) {
    gate[i] = float(i - count / 2);
    up[i] = std::sin(float(i));
    double x = gate[i];
    double sigmoid = x >= 0 ? 1 / (1 + std::exp(-x)) : std::exp(x) / (1 + std::exp(x));
    expected[i] = x * sigmoid * up[i];
  }
  Buffer<float> gates(gate), ups(up);
  swiglu<<<(count + threads - 1) / threads, threads>>>(gates.data(), ups.data(), count);
  gates.read(actual);
  compare("SwiGLU", actual, expected);
  for (int i = 0; i < count; ++i) {
    expected[i] = double(actual[i]) + up[i];
  }
  add_residual<<<(count + threads - 1) / threads, threads>>>(gates.data(), ups.data(), count);
  gates.read(actual);
  compare("residual", actual, expected);

  // The earlier winner belongs to a later lane.
  std::vector<float> logits(threads + 1, -5);
  logits[1] = logits[threads] = 8;
  std::vector<int> selected(1);
  Buffer<float> inputs(logits);
  Buffer<int> result(selected);
  argmax<<<1, threads>>>(inputs.data(), result.data(), logits.size());
  result.read(selected);
  if (selected[0] != 1) {
    std::fprintf(stderr, "argmax failed tie-breaking\n");
    std::exit(EXIT_FAILURE);
  }
  std::puts("argmax: lowest ID wins ties");
}

int main() {
  check_attention(1, 14, 2, 64, 1);
  check_attention(4, 14, 2, 64, 1);
  check_attention(4, 14, 2, 64, 20);
  check_attention(3, 4, 2, 7, 1);
  check_pointwise();
  check_norm(3, 13);
  check_norm(3, 896);
  check_linear(3, 13, 17, Bias::present);
  check_linear(1, 13, 17, Bias::absent);
  check_linear(3, 896, 896, Bias::present);
  check_linear(3, 896, 128, Bias::present);
  check_rope(14, 64);
  check_rope(2, 64);
  check_rope(3, 10);
}
