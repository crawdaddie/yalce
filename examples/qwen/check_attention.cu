#include "instruct_kernels.cu"
#include <cassert>
#include <cmath>
#include <initializer_list>

int main() {
  constexpr int heads = 14, kv_heads = 2, width = 64;
  constexpr int threads = 1024, capacity = 16384;
  constexpr int hidden = heads * width;
  constexpr int max_queries = 257;
  constexpr int batch_bytes = max_queries * hidden * sizeof(float);
  constexpr int elements = capacity * kv_heads * width;
  float *q, *keys, *values, *expected, *actual;
  assert(cudaMallocManaged(&q, batch_bytes) == cudaSuccess);
  assert(cudaMallocManaged(&keys, elements * sizeof(float)) == cudaSuccess);
  assert(cudaMallocManaged(&values, elements * sizeof(float)) == cudaSuccess);
  assert(cudaMallocManaged(&expected, batch_bytes) == cudaSuccess);
  assert(cudaMallocManaged(&actual, batch_bytes) == cudaSuccess);
  for (int i = 0; i < max_queries * hidden; ++i) {
    q[i] = sinf(i * 0.3f);
  }
  for (int i = 0; i < elements; ++i) {
    keys[i] = 3 * cosf(i * 0.31f);
    values[i] = sinf(i * 0.11f);
  }

  BF *qb, *kb, *vb, *out;
  assert(cudaMallocManaged(&qb, batch_bytes / 2) == cudaSuccess);
  assert(cudaMallocManaged(&out, batch_bytes / 2) == cudaSuccess);
  assert(cudaMallocManaged(&kb, elements * sizeof(BF)) == cudaSuccess);
  assert(cudaMallocManaged(&vb, elements * sizeof(BF)) == cudaSuccess);
  for (int i = 0; i < max_queries * hidden; ++i) {
    qb[i] = q[i];
    q[i] = qb[i];
  }
  for (int i = 0; i < elements; ++i) {
    kb[i] = keys[i];
    vb[i] = values[i];
    keys[i] = kb[i];
    values[i] = vb[i];
  }

  // Include short, uneven and full ranges with different local maxima.
  for (int length : {1, 3, 64, 129, 1025, capacity}) {
    attention<<<heads, threads>>>(q, keys, values, expected, length - 1, 1, heads, kv_heads, width);
    decode_attention<<<heads, threads>>>(qb, kb, vb, out, length - 1, 1, heads, kv_heads, width, nullptr);
    assert(cudaDeviceSynchronize() == cudaSuccess);
    for (int i = 0; i < hidden; ++i) {
      assert(fabsf(float(out[i]) - expected[i]) < 0.005f);
    }
  }
  // Check tile tails and causal masking after a cached prefix.
  constexpr int block = 128;
  constexpr int warps = block / 32;
  for (int offset : {0, 127}) {
    for (int rows : {2, 3, 4, 5, 63, 64, 65, 128, 257}) {
      attention<<<heads, block>>>(q, keys, values, expected, offset, rows, heads, kv_heads, width);
      int blocks = (kv_heads * rows + warps - 1) / warps;
      prefill_attention<<<blocks, block>>>(q, keys, values, actual, offset, rows, heads, kv_heads, width);
      assert(cudaDeviceSynchronize() == cudaSuccess);
      for (int i = 0; i < rows * hidden; ++i) {
        assert(actual[i] == expected[i]);
      }
      int tiles = (rows + query_rows - 1) / query_rows;
      int flash_blocks = tiles * heads;
      assert(cudaMemset(out, 0xff, batch_bytes / 2) == cudaSuccess);
      flash_attention<<<flash_blocks, block>>>(qb, kb, vb, out, offset, rows, heads, kv_heads, width);
      assert(cudaDeviceSynchronize() == cudaSuccess);
      for (int i = 0; i < rows * hidden; ++i) {
        assert(fabsf(float(out[i]) - expected[i]) < 0.025f);
      }
    }
  }
  cudaFree(qb);
  cudaFree(kb);
  cudaFree(vb);
  cudaFree(out);
  cudaFree(actual);
  cudaFree(expected);
  cudaFree(values);
  cudaFree(keys);
  cudaFree(q);
}
