
#include <cuda_bf16.h>
#include <math_constants.h>

using BF = __nv_bfloat16;

extern "C" __global__ void gather_embedding(const unsigned short *embedding,
                                            const int *token_ids,
                                            unsigned short *output, int hidden) {
  int index = blockIdx.x * blockDim.x + threadIdx.x;
  int token = blockIdx.y;

  if (index >= hidden) {
    return;
  }

  output[token * hidden + index] =
      embedding[(long long)token_ids[token] * hidden + index];
}

// Baseline kernels: contiguous token-major buffers, FP32 accumulation/output.
// Convert embedding BF16 once; keep activations FP32 while validating stages.
extern "C" __global__ void bf16_to_float(const __nv_bfloat16 *input,
                                        float *output, int count) {
  int i = blockIdx.x * blockDim.x + threadIdx.x;
  if (i < count) {
    output[i] = __bfloat162float(input[i]);
  }
}

__device__ float warp_sum(float sum) {
  constexpr unsigned full_warp = 0xffffffffu;
  for (int offset = warpSize / 2; offset; offset /= 2) {
    sum += __shfl_xor_sync(full_warp, sum, offset);
  }
  return sum;
}

// One warp per row, including single-token decode.
extern "C" __global__ void rms_norm(const float *input,
                                   const __nv_bfloat16 *weight, float *output,
                                   int rows, int hidden, double epsilon) {
  int row = (blockIdx.x * blockDim.x + threadIdx.x) / warpSize;
  int lane = threadIdx.x % warpSize;
  if (row >= rows) {
    return;
  }

  float sum = 0.0f;
  #pragma unroll 8
  for (int col = lane; col < hidden; col += warpSize) {
    float x = input[row * hidden + col];
    sum += x * x;
  }

  sum = warp_sum(sum);
  float scale = rsqrtf(sum / hidden + epsilon);
  #pragma unroll 8
  for (int col = lane; col < hidden; col += warpSize) {
    output[row * hidden + col] = input[row * hidden + col] * scale *
                                __bfloat162float(weight[col]);
  }
}

// Each warp streams one weight row. Both Qwen input widths are
// multiples of 128, so each lane consumes four values per iteration.
template<int inputs>
__device__ float dot_row(const float *input, const __nv_bfloat16 *weight) {
  const float4 *x4 = (const float4 *)input;
  const uint2 *w4 = (const uint2 *)weight;
  float first = 0.0f;
  float second = 0.0f;
  #pragma unroll
  for (int i = threadIdx.x % warpSize; i < inputs / 4; i += warpSize) {
    uint2 packed = __ldg(w4 + i);
    float4 x = __ldg(x4 + i);
    float2 low = __bfloat1622float2(
        *reinterpret_cast<const __nv_bfloat162 *>(&packed.x));
    float2 high = __bfloat1622float2(
        *reinterpret_cast<const __nv_bfloat162 *>(&packed.y));
    first = fmaf(x.x, low.x, first);
    first = fmaf(x.y, low.y, first);
    second = fmaf(x.z, high.x, second);
    second = fmaf(x.w, high.y, second);
  }
  return first + second;
}

extern "C" __global__ void linear(const float *input,
                                 const __nv_bfloat16 *weight,
                                 const __nv_bfloat16 *bias, float *output,
                                 int rows, int inputs, int outputs) {
  constexpr int hidden = 896;
  constexpr int intermediate = 4864;
  int lane = threadIdx.x % warpSize;
  int col = (blockIdx.x * blockDim.x + threadIdx.x) / warpSize;
  int row = blockIdx.y;
  if (row >= rows || col >= outputs) {
    return;
  }
  input += row * inputs;
  weight += (long long)col * inputs;
  float sum = 0.0f;
  if (inputs == hidden) {
    sum = dot_row<hidden>(input, weight);
  } else if (inputs == intermediate) {
    sum = dot_row<intermediate>(input, weight);
  } else {
    for (int k = lane; k < inputs; k += warpSize) {
      sum += input[k] * __bfloat162float(weight[k]);
    }
  }
  sum = warp_sum(sum);
  if (lane == 0) {
    output[row * outputs + col] = sum + (bias ? __bfloat162float(bias[col]) : 0.0f);
  }
}

// Prefill GEMM: each warp computes four columns across an 8-row tile,
// reusing weights across rows and inputs across columns.
extern "C" __global__ void linear_batch(const float *input,
                                        const __nv_bfloat16 *weight,
                                        const __nv_bfloat16 *bias, float *output,
                                        int rows, int inputs, int outputs) {
  constexpr int row_tile = 8;
  int lane = (int)threadIdx.x % warpSize;
  int warp = (int)(blockIdx.x * blockDim.x + threadIdx.x) / warpSize;
  int warps = (int)(gridDim.x * blockDim.x) / warpSize;
  int row_base = blockIdx.y * row_tile;
  if (row_base >= rows) {
    return;
  }
  int vectors = inputs / 4;

  constexpr int columns = 4;
  for (int base = warp * columns; base < outputs; base += warps * columns) {
    float sums[row_tile][columns] = {};
    #pragma unroll 1
    for (int i = lane; i < vectors; i += warpSize) {
      float2 low[columns], high[columns];
      #pragma unroll
      for (int c = 0; c < columns; ++c) {
        int col = base + c < outputs ? base + c : base;
        uint2 w = __ldg((const uint2 *)(weight + col * inputs) + i);
        low[c] = __bfloat1622float2(*(const __nv_bfloat162 *)&w.x);
        high[c] = __bfloat1622float2(*(const __nv_bfloat162 *)&w.y);
      }
      #pragma unroll
      for (int r = 0; r < row_tile; ++r) {
        int row = min(row_base + r, rows - 1);
        float4 x = __ldg((const float4 *)(input + row * inputs) + i);
        #pragma unroll
        for (int c = 0; c < columns; ++c) {
          float &sum = sums[r][c];
          sum = fmaf(x.x, low[c].x, sum);
          sum = fmaf(x.y, low[c].y, sum);
          sum = fmaf(x.z, high[c].x, sum);
          sum = fmaf(x.w, high[c].y, sum);
        }
      }
    }

    #pragma unroll
    for (int r = 0; r < row_tile; ++r) {
      int row = row_base + r;
      if (row >= rows) {
        continue;
      }
      #pragma unroll
      for (int c = 0; c < columns; ++c) {
        int col = base + c;
        float sum = warp_sum(sums[r][c]);
        if (lane == 0 && col < outputs) {
          output[row * outputs + col] = sum + (bias ? __bfloat162float(bias[col]) : 0.0f);
        }
      }
    }
  }
}

// Unpack interleaved projection rows into contiguous planes:
// output = plane0[rows*w0] ++ plane1[rows*w1] ++ plane2[rows*(packed-w0-w1)].
template<class T>
static __device__ void unpack(const T *packed, T *planes, int rows,
                              int packed_width, int first_width, int second_width) {
  int i = blockIdx.x * blockDim.x + threadIdx.x;
  if (i >= rows * packed_width) {
    return;
  }
  int row = i / packed_width;
  int col = i % packed_width;
  if (col < first_width) {
    planes[row * first_width + col] = packed[i];
  } else if (col < first_width + second_width) {
    planes[rows * first_width + row * second_width + col - first_width] = packed[i];
  } else {
    int width = packed_width - first_width - second_width;
    int base = rows * (first_width + second_width);
    planes[base + row * width + col - first_width - second_width] = packed[i];
  }
}

extern "C" __global__ void split_planes(const float *packed, float *planes,
                                        int rows, int width, int first, int second) {
  unpack(packed, planes, rows, width, first, second);
}

extern "C" __global__ void split_bf(const BF *packed, BF *planes,
                                    int rows, int width, int first, int second) {
  unpack(packed, planes, rows, width, first, second);
}

// Uploaded once per replay. The first field doubles as the embedding ID.
struct DecodeState {
  int token, position, seed;
};

extern "C" __global__ void append_kv(BF *keys, BF *values, const BF *k,
                                      const BF *v, int width, const DecodeState *state) {
  int i = blockIdx.x * blockDim.x + threadIdx.x;
  if (i < width) {
    int index = state->position * width + i;
    keys[index] = k[i];
    values[index] = v[i];
  }
}

// Qwen rotates matching coordinates in two halves, not adjacent pairs.
// Q and K use separate launches: [tokens, 14, 64] and [tokens, 2, 64].
extern "C" __global__ void rope(BF *values, int offset,
                               int tokens, int heads, int width, double theta,
                               const DecodeState *state) {
  if (state) {
    offset = state->position;
  }
  int pair = blockIdx.x * blockDim.x + threadIdx.x;
  int half = width / 2;
  int pairs = tokens * heads * half;
  if (pair >= pairs) {
    return;
  }

  int coordinate = pair % half;
  int head = pair / half;
  int token = head / heads;
  float angle = (offset + token) * powf((float)theta, -2.0f * coordinate / width);
  float sine, cosine;
  sincosf(angle, &sine, &cosine);
  int first = head * width + coordinate;
  int second = first + half;
  float x = values[first];
  float y = values[second];
  values[first] = x * cosine - y * sine;
  values[second] = y * cosine + x * sine;
}
// Only new queries attend to the cached prefix and their causal suffix.
extern "C" __global__ void attention_scores(
    const float *q, const float *k, float *scores,
    int queries, int tokens, int heads, int kv_heads, int width) {
  int i = blockIdx.x * blockDim.x + threadIdx.x;
  if (i >= heads * queries * tokens) {
    return;
  }
  int key = i % tokens;
  int query = (i / tokens) % queries;
  int head = i / (queries * tokens);
  if (key > tokens - queries + query) {
    scores[i] = -CUDART_INF_F;
    return;
  }
  int kv_head = head / (heads / kv_heads);
  float sum = 0.0f;
  for (int d = 0; d < width; ++d) {
    sum += q[(query * heads + head) * width + d] *
           k[(key * kv_heads + kv_head) * width + d];
  }
  scores[i] = sum * rsqrtf((float)width);
}

// Stable softmax; masked entries become exactly zero.
extern "C" __global__ void softmax(float *scores, int rows, int columns) {
  int row = blockIdx.x * blockDim.x + threadIdx.x;
  if (row >= rows) {
    return;
  }
  float *values = scores + row * columns;
  float maximum = -CUDART_INF_F;
  for (int i = 0; i < columns; ++i) {
    maximum = fmaxf(maximum, values[i]);
  }
  float sum = 0.0f;
  for (int i = 0; i < columns; ++i) {
    values[i] = expf(values[i] - maximum);
    sum += values[i];
  }
  for (int i = 0; i < columns; ++i) {
    values[i] /= sum;
  }
}

extern "C" __global__ void attention_values(
    const float *scores, const float *v, float *output,
    int queries, int tokens, int heads, int kv_heads, int width) {
  int i = blockIdx.x * blockDim.x + threadIdx.x;
  if (i >= queries * heads * width) {
    return;
  }
  int d = i % width;
  int head = (i / width) % heads;
  int query = i / (heads * width);
  int kv_head = head / (heads / kv_heads);
  float sum = 0.0f;
  for (int key = 0; key <= tokens - queries + query; ++key) {
    sum += scores[(head * queries + query) * tokens + key] *
           v[(key * kv_heads + kv_head) * width + d];
  }
  output[i] = sum;
}

struct Partial {
  float maximum, denom, low, high;
};

// Each lane accumulates two coordinates under the same softmax scale.
template<class T>
static __device__ __forceinline__ Partial attend_range(
    const T *qrow, const T *keys, const T *values,
    int begin, int end, int kv_head, int kv_heads, int width, float scale) {
  int lane = threadIdx.x % warpSize;
  float q0 = lane < width ? float(qrow[lane]) : 0.0f;
  float q1 = lane + warpSize < width ? float(qrow[lane + warpSize]) : 0.0f;

  float max_score = -CUDART_INF_F;
  float denom = 0.0f;
  float acc0 = 0.0f;
  float acc1 = 0.0f;
  #pragma unroll 4
  for (int key = begin; key < end; ++key) {
    const T *krow = keys + (key * kv_heads + kv_head) * width;
    float dot = 0.0f;
    if (lane < width) dot += q0 * float(krow[lane]);
    if (lane + warpSize < width) dot += q1 * float(krow[lane + warpSize]);
    dot = warp_sum(dot) * scale;

    float next_max = fmaxf(max_score, dot);
    float alpha = expf(max_score - next_max);
    float weight = expf(dot - next_max);
    denom = denom * alpha + weight;

    const T *vrow = values + (key * kv_heads + kv_head) * width;
    if (lane < width) acc0 = acc0 * alpha + weight * float(vrow[lane]);
    if (lane + warpSize < width) acc1 = acc1 * alpha + weight * float(vrow[lane + warpSize]);
    max_score = next_max;
  }

  return {max_score, denom, acc0, acc1};
}

// One warp per (head, query): online softmax over cached keys, then V sum.
// shortcut: head width <= 64, upgrade when model head width changes.
extern "C" __global__ void attention(
    const float *q, const float *keys, const float *values, float *output,
    int offset, int queries, int heads, int kv_heads, int width) {
  int lane = (int)threadIdx.x % warpSize;
  int warp = (int)(blockIdx.x * blockDim.x + threadIdx.x) / warpSize;
  int warps = (int)(gridDim.x * blockDim.x) / warpSize;
  int total = heads * queries;
  float scale = rsqrtf((float)width);

  for (int task = warp; task < total; task += warps) {
    int query = task / heads;
    int head = task % heads;
    int position = offset + query;
    int kv_head = head / (heads / kv_heads);
    const float *qrow = q + (query * heads + head) * width;
    Partial sum = attend_range(qrow, keys, values, 0, position + 1,
                               kv_head, kv_heads, width, scale);
    float inv = 1.0f / sum.denom;
    float *orow = output + (query * heads + head) * width;
    if (lane < width) orow[lane] = sum.low * inv;
    if (lane + warpSize < width) orow[lane + warpSize] = sum.high * inv;
  }
}

// Qwen groups seven query heads at one position under the same KV head.
// A warp loads each key and value once for the whole group.
extern "C" __global__ void prefill_attention(
    const float *q, const float *keys, const float *values, float *output,
    int offset, int queries, int heads, int kv_heads, int width) {
  constexpr int group = 7;
  int lane = threadIdx.x % warpSize;
  int warp = (blockIdx.x * blockDim.x + threadIdx.x) / warpSize;
  int warps = gridDim.x * blockDim.x / warpSize;
  float scale = rsqrtf((float)width);

  for (int task = warp; task < queries * kv_heads; task += warps) {
    int query = task / kv_heads;
    int kv_head = task % kv_heads;
    int base = (query * heads + kv_head * group) * width + lane;
    float low[group], high[group];
    Partial sums[group];
    #pragma unroll
    for (int h = 0; h < group; ++h) {
      low[h] = q[base + h * width];
      high[h] = q[base + h * width + warpSize];
      sums[h] = {-CUDART_INF_F, 0, 0, 0};
    }

    #pragma unroll 1
    for (int key = 0; key <= offset + query; ++key) {
      int i = (key * kv_heads + kv_head) * width + lane;
      float k0 = keys[i], k1 = keys[i + warpSize];
      float v0 = values[i], v1 = values[i + warpSize];
      #pragma unroll
      for (int h = 0; h < group; ++h) {
        float dot = warp_sum(fmaf(high[h], k1, low[h] * k0)) * scale;
        Partial &s = sums[h];
        float maximum = fmaxf(s.maximum, dot);
        float alpha = expf(s.maximum - maximum);
        float weight = expf(dot - maximum);
        s.denom = s.denom * alpha + weight;
        s.low = s.low * alpha + weight * v0;
        s.high = s.high * alpha + weight * v1;
        s.maximum = maximum;
      }
    }

    #pragma unroll
    for (int h = 0; h < group; ++h) {
      float inv = 1.0f / sums[h].denom;
      output[base + h * width] = sums[h].low * inv;
      output[base + h * width + warpSize] = sums[h].high * inv;
    }
  }
}

// One block per head. Warp zero combines independently normalized ranges.
extern "C" __global__ void decode_attention(
    const BF *q, const BF *keys, const BF *values, BF *output,
    int offset, int queries, int heads, int kv_heads, int width,
    const DecodeState *state) {
  constexpr int max_threads = 1024;
  __shared__ Partial ranges[max_threads];
  int lane = threadIdx.x % warpSize;
  int warp = threadIdx.x / warpSize;
  int warps = blockDim.x / warpSize;
  int head = blockIdx.x;
  int count = (state ? state->position : offset) + 1;
  int begin = count * warp / warps;
  int end = count * (warp + 1) / warps;
  ranges[threadIdx.x] = attend_range(q + head * width, keys, values, begin, end,
                                    head / (heads / kv_heads), kv_heads, width,
                                    rsqrtf((float)width));
  __syncthreads();
  if (warp != 0) {
    return;
  }

  float maximum = -CUDART_INF_F;
  for (int i = lane; i < blockDim.x; i += warpSize) {
    maximum = fmaxf(maximum, ranges[i].maximum);
  }
  float denom = 0, low = 0, high = 0;
  for (int i = lane; i < blockDim.x; i += warpSize) {
    Partial part = ranges[i];
    float scale = expf(part.maximum - maximum);
    denom += part.denom * scale;
    low += part.low * scale;
    high += part.high * scale;
  }
  BF *row = output + head * width;
  if (lane < width) {
    row[lane] = low / denom;
  }
  if (lane + warpSize < width) {
    row[lane + warpSize] = high / denom;
  }
}

extern "C" __global__ void add_residual(float *values, const float *skip, int count) {
  int i = blockIdx.x * blockDim.x + threadIdx.x;
  if (i < count) {
    values[i] += skip[i];
  }
}

extern "C" __global__ void swiglu(float *gate, const float *up, int count) {
  int i = blockIdx.x * blockDim.x + threadIdx.x;
  if (i < count) {
    float x = gate[i];
    gate[i] = (x / (1.0f + expf(-x))) * up[i];
  }
}

// Keep the lowest ID on ties across both reduction passes.
__device__ int better(const float *values, int a, int b) {
  return values[b] > values[a] || (values[b] == values[a] && b < a) ? b : a;
}

__device__ int block_best(const float *values, int best) {
  constexpr unsigned full_warp = 0xffffffffu;
  __shared__ int winners[32];
  int lane = threadIdx.x % warpSize;
  int warp = threadIdx.x / warpSize;
  for (int step = warpSize / 2; step; step /= 2) {
    best = better(values, best, __shfl_xor_sync(full_warp, best, step));
  }
  if (lane == 0) {
    winners[warp] = best;
  }
  __syncthreads();
  best = winners[0];
  for (int i = 1; i < blockDim.x / warpSize; ++i) {
    best = better(values, best, winners[i]);
  }
  return best;
}

// One block per finalist. The next launch reads one finalist per thread.
extern "C" __global__ void finalists(const float *values, int *ids, int count) {
  int best = 0;
  float score = values[0];
  for (int i = blockIdx.x * blockDim.x + threadIdx.x; i < count;
       i += gridDim.x * blockDim.x) {
    if (values[i] > score) {
      score = values[i];
      best = i;
    }
  }
  best = block_best(values, best);
  if (threadIdx.x == 0) {
    ids[blockIdx.x] = best;
  }
}

extern "C" __global__ void argmax(const float *values, int *ids) {
  int best = block_best(values, ids[threadIdx.x]);
  if (threadIdx.x == 0) {
    ids[0] = best;
  }
}

// Temperature sampling with top-k and top-p truncation.
// Logits become unnormalized probabilities in place during the pass.
extern "C" __global__ void sample(float *values, int *output, int count,
                                  double temperature, int top_k, double top_p,
                                  int seed, const DecodeState *state) {
  if (state) {
    seed = state->seed;
  }
  constexpr int threads = 128;
  __shared__ float shared[threads];
  int lane = (int)threadIdx.x;
  float inv_temp = 1.0f / (float)temperature;

  float max_logit = values[block_best(values, output[lane])];
  __syncthreads();  // All warps must read the winner before overwriting logits.

  // Every positive bisection threshold is at least upper / 2^steps.
  constexpr int steps = 20;
  constexpr float upper = 1.000001f;
  constexpr int slots = 64;
  __shared__ float candidates[slots][threads];
  __shared__ int counts[threads];
  int used = 0;
  float local_sum = 0.0f;
  float *probs = values;
  #pragma unroll 8
  for (int i = lane; i < count; i += blockDim.x) {
    float p = expf((values[i] - max_logit) * inv_temp);
    probs[i] = p;
    local_sum += p;
    if (p >= upper / (1 << steps)) {
      if (used < slots) {
        candidates[used][lane] = p;
      }
      ++used;
    }
  }
  shared[lane] = local_sum;
  __syncthreads();
  if (lane == 0) {
    float sum = 0.0f;
    for (int i = 0; i < blockDim.x; ++i) {
      sum += shared[i];
    }
    shared[0] = sum;
  }
  __syncthreads();
  float target = (float)top_p * shared[0];
  bool by_count = top_k > 0 && top_k < count;
  bool by_mass = top_p > 0.0 && top_p < 1.0;
  __syncthreads();

  // Either test accepts a threshold below the larger of the two cutoffs.
  float cutoff = 0.0f;
  float hi = upper;
  for (int iter = 0; iter < steps && (by_count || by_mass); ++iter) {
    float mid = 0.5f * (cutoff + hi);
    int kept = 0;
    float mass = 0.0f;
    // Dense lanes fall back to the original probabilities in token order.
    int n = used <= slots ? used : (count + threads - 1 - lane) / threads;
    for (int j = 0; j < n; ++j) {
      float p = used <= slots ? candidates[j][lane] : probs[j * threads + lane];
      if (p >= mid) {
        ++kept;
        mass += p;
      }
    }
    counts[lane] = kept;
    shared[lane] = mass;
    __syncthreads();
    if (lane == 0) {
      for (int i = 1; i < threads; ++i) {
        kept += counts[i];
        mass += shared[i];
      }
      counts[0] = (by_count && kept >= top_k) || (by_mass && mass >= target);
    }
    __syncthreads();
    if (counts[0]) {
      cutoff = mid;
    } else {
      hi = mid;
    }
    __syncthreads();
  }

  int chunk = (count + blockDim.x - 1) / blockDim.x;
  int start = lane * chunk;
  int end = start + chunk;
  if (end > count) end = count;
  float local_kept = 0.0f;
  #pragma unroll 8
  for (int i = start; i < end; ++i) {
    if (probs[i] >= cutoff) {
      local_kept += probs[i];
    }
  }
  shared[lane] = local_kept;
  __syncthreads();
  if (lane == 0) {
    float acc = 0.0f;
    for (int i = 0; i < blockDim.x; ++i) {
      acc += shared[i];
      shared[i] = acc;
    }
  }
  __syncthreads();

  if (lane == 0) {
    unsigned int r = (unsigned int)seed * 1664525u + 1013904223u;
    r ^= r >> 16;
    r *= 0x7feb352du;
    r ^= r >> 15;
    float u = (float)(r & 0xffffffu) / 16777216.0f;
    float target = u * shared[blockDim.x - 1];
    int chosen = blockDim.x - 1;
    for (int i = 0; i < blockDim.x; ++i) {
      if (target <= shared[i]) {
        chosen = i;
        break;
      }
    }
    float prefix = chosen == 0 ? 0.0f : shared[chosen - 1];
    float local_target = target - prefix;
    int first = chosen * chunk;
    int last = first + chunk;
    if (last > count) last = count;
    float acc = 0.0f;
    int best = count - 1;
    bool found = false;
    for (int i = first; i < last; ++i) {
      if (probs[i] < cutoff) continue;
      acc += probs[i];
      if (acc >= local_target) {
        best = i;
        found = true;
        break;
      }
    }
    if (!found) {
      float best_prob = -1.0f;
      for (int i = 0; i < count; ++i) {
        if (probs[i] > best_prob) {
          best_prob = probs[i];
          best = i;
        }
      }
    }
    output[0] = best;
  }
}

// A warp owns a 16x8 FP32 accumulator. Each four-lane group owns two rows.
struct Tile {
  float x, y, z, w;
};

static __device__ unsigned pair_bits(float a, float b) {
  __nv_bfloat162 pair = __floats2bfloat162_rn(a, b);
  return *reinterpret_cast<unsigned *>(&pair);
}

static __device__ unsigned load_pair(const float *p) {
  return pair_bits(p[0], p[1]);
}

static __device__ void mma(Tile &d, uint4 a, unsigned b0, unsigned b1) {
  asm("mma.sync.aligned.m16n8k16.row.col.f32.bf16.bf16.f32 "
      "{%0,%1,%2,%3}, {%4,%5,%6,%7}, {%8,%9}, {%0,%1,%2,%3};"
      : "+f"(d.x), "+f"(d.y), "+f"(d.z), "+f"(d.w)
      : "r"(a.x), "r"(a.y), "r"(a.z), "r"(a.w), "r"(b0), "r"(b1));
}

// Keep each 16-byte copy aligned and distribute adjacent rows across banks.
static __device__ int tile_index(int row, int col) {
  return row * 64 + (col ^ ((row % 8) * 8));
}

constexpr int query_rows = 64;
constexpr int key_rows = 64;
constexpr int plane_size = key_rows * 64;

static __device__ void stage_kv(BF *tile, const BF *keys, const BF *values,
                                int pitch, int start, int end) {
  constexpr int threads = query_rows / 16 * 32;
  #pragma unroll
  for (int i = 0; i < key_rows * 8; i += threads) {
    int row = (threadIdx.x + i) / 8;
    int col = threadIdx.x % 8 * 8;
    int src = min(start + row, end - 1) * pitch + col;
    unsigned dst = __cvta_generic_to_shared(tile + tile_index(row, col));
    asm volatile("cp.async.cg.shared.global [%0], [%1], 16;" :: "r"(dst), "l"(keys + src) : "memory");
    asm volatile("cp.async.cg.shared.global [%0], [%1], 16;" :: "r"(dst + plane_size * static_cast<unsigned>(sizeof(BF))), "l"(values + src) : "memory");
  }
  asm volatile("cp.async.commit_group;" ::: "memory");
}

// Each four-lane group reduces one row across the entire key tile.
static __device__ float normalize_tile(float (&scores)[key_rows / 4],
                                       int remaining, float &maximum, float &denom) {
  constexpr unsigned mask = 0xffffffffu;
  constexpr float log2e = 1.44269504089f;
  constexpr float scale = log2e / 8.f;  // Divide by sqrt(head width) before exp2.
  int col = 2 * (threadIdx.x % 4);
  float m = -CUDART_INF_F;
  #pragma unroll
  for (int i = 0; i < key_rows / 4; ++i) {
    if (col + i / 2 * 8 + i % 2 >= remaining) {
      scores[i] = -CUDART_INF_F;
    }
    m = fmaxf(m, scores[i]);
  }
  m = fmaxf(m, __shfl_xor_sync(mask, m, 1));
  m = fmaxf(m, __shfl_xor_sync(mask, m, 2));
  m = fmaxf(maximum, m * scale);
  float rescale = exp2f(maximum - m);
  maximum = m;
  float sum = 0;
  #pragma unroll
  for (int i = 0; i < key_rows / 4; ++i) {
    scores[i] = exp2f(scores[i] * scale - m);
    sum += scores[i];
  }
  sum += __shfl_xor_sync(mask, sum, 1);
  sum += __shfl_xor_sync(mask, sum, 2);
  denom = denom * rescale + sum;
  return rescale;
}

static __device__ unsigned bf_pair(const BF *p) {
  return *reinterpret_cast<const unsigned *>(p);
}

// Tail warps must participate in staging and synchronization.
extern "C" __global__ void flash_attention(
    const BF *q, const BF *keys, const BF *values, BF *output,
    int offset, int queries, int heads, int kv_heads, int width) {
  __shared__ __align__(16) BF tiles[2][2 * plane_size];
  int task = blockIdx.x;
  int block_start = task / heads * query_rows;
  int first = block_start + threadIdx.x / warpSize * 16;
  int head = task % heads;
  int kv = head / (heads / kv_heads);
  int row = threadIdx.x % warpSize / 4;
  int col = threadIdx.x % 4 * 2;
  int stride = heads * width;
  int pitch = kv_heads * width;
  int end = offset + min(block_start + query_rows, queries);
  int r0 = min(first + row, queries - 1);
  int r1 = min(first + row + 8, queries - 1);
  uint4 query[4];
  #pragma unroll
  for (int i = 0; i < 4; ++i) {
    const BF *p = q + head * width + col + i * 16;
    query[i] = make_uint4(bf_pair(p + r0 * stride), bf_pair(p + r1 * stride),
                          bf_pair(p + r0 * stride + 8), bf_pair(p + r1 * stride + 8));
  }
  Tile acc[8] = {};
  float m0 = -CUDART_INF_F, m1 = -CUDART_INF_F, s0 = 0, s1 = 0;
  keys += kv * width;
  values += kv * width;
  stage_kv(tiles[0], keys, values, pitch, 0, end);
  for (int start = 0; start < end; start += key_rows) {
    int slot = start / key_rows % 2;
    asm volatile("cp.async.wait_group 0;" ::: "memory");
    __syncthreads();
    if (start + key_rows < end) {
      stage_kv(tiles[1 - slot], keys, values, pitch, start + key_rows, end);
    }
    float top[key_rows / 4], bottom[key_rows / 4];
    #pragma unroll
    for (int j = 0; j < key_rows / 8; ++j) {
      Tile score = {};
      int key = row + j * 8;
      #pragma unroll
      for (int i = 0; i < 4; ++i) {
        int x = col + i * 16;
        mma(score, query[i], bf_pair(tiles[slot] + tile_index(key, x)),
            bf_pair(tiles[slot] + tile_index(key, x + 8)));
      }
      top[2*j] = score.x;
      top[2*j+1] = score.y;
      bottom[2*j] = score.z;
      bottom[2*j+1] = score.w;
    }
    float scale0 = normalize_tile(top, offset + r0 + 1 - start, m0, s0);
    float scale1 = normalize_tile(bottom, offset + r1 + 1 - start, m1, s1);
    #pragma unroll
    for (int i = 0; i < 8; ++i) {
      Tile &t = acc[i];
      t.x *= scale0;
      t.y *= scale0;
      t.z *= scale1;
      t.w *= scale1;
    }
    const BF *v = tiles[slot] + plane_size;
    #pragma unroll
    for (int j = 0; j < key_rows / 16; ++j) {
      int p = 4 * j;
      uint4 probs = make_uint4(pair_bits(top[p], top[p+1]), pair_bits(bottom[p], bottom[p+1]),
                               pair_bits(top[p+2], top[p+3]), pair_bits(bottom[p+2], bottom[p+3]));
      int k = col + j * 16;
      #pragma unroll
      for (int i = 0; i < 8; ++i) {
        int x = i * 8 + row;
        mma(acc[i], probs, pair_bits(v[tile_index(k,x)], v[tile_index(k+1,x)]),
            pair_bits(v[tile_index(k+8,x)], v[tile_index(k+9,x)]));
      }
    }
  }
  #pragma unroll
  for (int i = 0; i < 8; ++i) {
    BF *out = output + head * width + i * 8 + col;
    if (first + row < queries) {
      out[r0 * stride] = acc[i].x / s0;
      out[r0 * stride + 1] = acc[i].y / s0;
    }
    if (first + row + 8 < queries) {
      out[r1 * stride] = acc[i].z / s1;
      out[r1 * stride + 1] = acc[i].w / s1;
    }
  }
}

// Reuse each activation fragment across four 16x8 Tensor Core products.
extern "C" __global__ void tensor_linear(const float *input,
    const __nv_bfloat16 *weight, const __nv_bfloat16 *bias, float *output,
    int rows, int inputs, int outputs) {
  constexpr int columns = 32;
  int warp = (blockIdx.x * blockDim.x + threadIdx.x) / warpSize;
  int first = warp * columns;
  if (first >= outputs) {
    return;
  }
  int row = blockIdx.y * 16 + threadIdx.x % warpSize / 4;
  int lane = threadIdx.x % 4 * 2;
  const float *x = input + min(row, rows - 1) * inputs + lane;
  const float *y = input + min(row + 8, rows - 1) * inputs + lane;
  Tile acc[4] = {};
  #pragma unroll 2
  for (int k = 0; k < inputs; k += 16) {
    uint4 a = make_uint4(load_pair(x+k), load_pair(y+k), load_pair(x+k+8), load_pair(y+k+8));
    #pragma unroll
    for (int i = 0; i < 4; ++i) {
      int col = first + i * 8 + threadIdx.x % warpSize / 4;
      auto w = reinterpret_cast<const unsigned *>(weight + col * inputs + k + lane);
      mma(acc[i], a, w[0], w[4]);
    }
  }
  #pragma unroll
  for (int i = 0; i < 4; ++i) {
    int col = first + i * 8 + lane;
    float b0 = bias ? __bfloat162float(bias[col]) : 0;
    float b1 = bias ? __bfloat162float(bias[col + 1]) : 0;
    if (row < rows) {
      output[row * outputs + col] = acc[i].x + b0;
      output[row * outputs + col + 1] = acc[i].y + b1;
    }
    if (row + 8 < rows) {
      output[(row + 8) * outputs + col] = acc[i].z + b0;
      output[(row + 8) * outputs + col + 1] = acc[i].w + b1;
    }
  }
}



extern "C" __global__ void norm_bf(const BF *input, const BF *weight, BF *output,
                                   int rows, int hidden, double epsilon) {
  int row = (blockIdx.x * blockDim.x + threadIdx.x) / warpSize;
  if (row >= rows) {
    return;
  }
  int lane = threadIdx.x % warpSize;
  float sum = 0;
  for (int col = lane; col < hidden; col += warpSize) {
    float x = input[row * hidden + col];
    sum += x * x;
  }
  float scale = rsqrtf(warp_sum(sum) / hidden + epsilon);
  for (int col = lane; col < hidden; col += warpSize) {
    int i = row * hidden + col;
    output[i] = float(input[i]) * scale * float(weight[col]);
  }
}

extern "C" __global__ void vector_bf(const BF *x, const BF *w, const BF *bias,
                                     BF *out, int inputs, int outputs, int accumulate) {
  int col = (blockIdx.x * blockDim.x + threadIdx.x) / warpSize;
  if (col >= outputs) {
    return;
  }
  int lane = threadIdx.x % warpSize;
  float sum = 0;
  for (int i = lane; i < inputs; i += warpSize) {
    sum = fmaf(float(x[i]), float(w[col * inputs + i]), sum);
  }
  sum = warp_sum(sum);
  if (lane == 0) {
    out[col] = sum + (bias ? float(bias[col]) : 0.f) + (accumulate ? float(out[col]) : 0.f);
  }
}

extern "C" __global__ void bias_bf(BF *out, const BF *bias, int width, int count) {
  int i = blockIdx.x * blockDim.x + threadIdx.x;
  if (i < count) {
    out[i] = float(out[i]) + float(bias[i % width]);
  }
}

// Consume packed gate/up directly, without a separate unpack pass.
extern "C" __global__ void gated_bf(const BF *gate, const BF *up, BF *out,
                                    int width, int count) {
  int i = blockIdx.x * blockDim.x + threadIdx.x;
  if (i < count) {
    int index = up ? i : i + i / width * width;
    float x = gate[index];
    float y = up ? up[i] : gate[index + width];
    out[i] = x / (1.f + expf(-x)) * y;
  }
}
