#include "instruct_kernels.cu"
#include <cassert>
#include <cmath>

int main() {
  constexpr int threads = 128;
  constexpr int vocab = 151936;
  float *scores;
  int *ids;
  assert(cudaMallocManaged(&scores, vocab * sizeof(float)) == cudaSuccess);
  assert(cudaMallocManaged(&ids, threads * sizeof(int)) == cudaSuccess);

  // The earlier tied winner belongs to a later block.
  constexpr int first = threads + 1;
  constexpr int last = threads * threads;
  for (int i = 0; i < vocab; ++i) {
    scores[i] = -100;
  }
  scores[first] = scores[last] = 0;
  finalists<<<threads, threads>>>(scores, ids, vocab);
  argmax<<<1, threads>>>(scores, ids);
  assert(cudaDeviceSynchronize() == cudaSuccess && ids[0] == first);

  // Seed 2 draws 0.966. With masses 6:3:1 it picks the last retained ID.
  auto draw = [&](int k, double p, float background) {
    for (int i = 0; i < vocab; ++i) {
      scores[i] = background;
    }
    scores[first] = std::log(6.f);
    scores[last] = std::log(3.f);
    scores[vocab - 1] = 0;
    finalists<<<threads, threads>>>(scores, ids, vocab);
    sample<<<1, threads>>>(scores, ids, vocab, 1., k, p, 2, nullptr);
    assert(cudaDeviceSynchronize() == cudaSuccess);
    return ids[0];
  };
  assert(draw(3, 0.8, -100) == last);
  assert(draw(1, 0.8, -100) == first);
  assert(draw(0, 1., -100) == vocab - 1);
  // Dense probabilities exceed the shared candidate buffer.
  assert(draw(2, 1., -1) == last);
  cudaFree(ids);
  cudaFree(scores);
}
