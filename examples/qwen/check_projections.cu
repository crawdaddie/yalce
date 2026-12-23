#include "instruct_kernels.cu"
#include <cassert>
#include <initializer_list>

// Distinct rows and columns expose incorrect plane offsets and tile tails.
static void check_planes(int rows, int first, int second, int outputs) {
  constexpr int inputs = 896;
  constexpr int threads = 128;
  constexpr int tile = 8;
  float *input, *output, *packed;
  __nv_bfloat16 *weight, *bias;
  assert(cudaMallocManaged(&input, rows * inputs * sizeof(float)) == cudaSuccess);
  assert(cudaMallocManaged(&output, rows * outputs * sizeof(float)) == cudaSuccess);
  assert(cudaMallocManaged(&packed, rows * outputs * sizeof(float)) == cudaSuccess);
  assert(cudaMallocManaged(&weight, outputs * inputs * sizeof(*weight)) == cudaSuccess);
  assert(cudaMallocManaged(&bias, outputs * sizeof(*bias)) == cudaSuccess);
  for (int i = 0; i < outputs; ++i) {
    bias[i] = float(-i);
  }
  for (int i = 0; i < rows * inputs; ++i) {
    input[i] = i / inputs + 1;
  }
  for (int i = 0; i < outputs * inputs; ++i) {
    weight[i] = float(i / inputs + 1);
  }

  constexpr int warps = threads / 32;
  constexpr int columns = warps * 4;
  dim3 grid((outputs + columns - 1) / columns, (rows + tile - 1) / tile);
  if (rows == 1) {
    linear<<<(outputs + warps - 1) / warps, threads>>>(input, weight, bias, output,
                                                      rows, inputs, outputs);
  } else {
    if (outputs % 32 == 0) {
      dim3 tiles((outputs + 32 * warps - 1) / (32 * warps), (rows + 15) / 16);
      tensor_linear<<<tiles, threads>>>(input, weight, bias, packed, rows, inputs, outputs);
    } else {
      linear_batch<<<grid, threads>>>(input, weight, bias, packed, rows, inputs, outputs);
    }
    split_planes<<<(rows * outputs + threads - 1) / threads, threads>>>(
        packed, output, rows, outputs, first, second);
  }
  assert(cudaDeviceSynchronize() == cudaSuccess);
  int index = 0;
  int start = 0;
  for (int width : {first, second, outputs - first - second}) {
    for (int row = 0; row < rows; ++row) {
      for (int col = start; col < start + width; ++col) {
        assert(output[index++] == inputs * (row + 1) * (col + 1) - col);
      }
    }
    start += width;
  }
  cudaFree(packed);
  cudaFree(bias);
  cudaFree(weight);
  cudaFree(output);
  cudaFree(input);
}

static void check_fusion() {
  constexpr int width = 4, count = 2 * width;
  BF *packed, *out;
  assert(cudaMallocManaged(&packed, 2 * count * sizeof(BF)) == cudaSuccess);
  assert(cudaMallocManaged(&out, count * sizeof(BF)) == cudaSuccess);
  for (int i = 0; i < 2 * count; ++i) {
    packed[i] = float(i - width);
  }
  gated_bf<<<1, 32>>>(packed, nullptr, out, width, count);
  assert(cudaDeviceSynchronize() == cudaSuccess);
  for (int i = 0; i < count; ++i) {
    float x = i < width ? i - width : i;
    assert(out[i] == BF(x / (1.f + expf(-x)) * (x + width)));
  }

  // Two projection rows accumulate into an existing residual.
  out[0] = 1.f;
  out[1] = -1.f;
  vector_bf<<<1, 128>>>(packed, packed, nullptr, out, width, 2, 1);
  assert(cudaDeviceSynchronize() == cudaSuccess);
  assert(float(out[0]) == 31.f && float(out[1]) == -11.f);
  cudaFree(out);
  cudaFree(packed);
}

int main() {
  check_fusion();
  for (int rows : {1, 7, 8, 9, 16, 17}) {
    check_planes(rows, 128, 32, 192);
    check_planes(rows, 14, 2, 18);
    check_planes(rows, 12, 12, 24);
    check_planes(rows, 15, 0, 15);
  }
}
