#include "instruct_kernels.cu"
#include <cublas_v2.h>
#include <cassert>
#include <cstdio>
#include <initializer_list>

template<class T> T *buffer(size_t count) {
  T *p;
  assert(cudaMalloc(&p, count * sizeof(T)) == cudaSuccess);
  assert(cudaMemset(p, 0, count * sizeof(T)) == cudaSuccess);
  return p;
}

template<class F> void measure(const char *label, F run) {
  constexpr int repeats = 5;
  cudaEvent_t start, stop;
  assert(cudaEventCreate(&start) == cudaSuccess);
  assert(cudaEventCreate(&stop) == cudaSuccess);
  run();
  assert(cudaEventRecord(start) == cudaSuccess);
  for (int i = 0; i < repeats; ++i) {
    run();
  }
  assert(cudaEventRecord(stop) == cudaSuccess);
  assert(cudaEventSynchronize(stop) == cudaSuccess);
  float ms;
  assert(cudaEventElapsedTime(&ms, start, stop) == cudaSuccess);
  printf("%-20s %9.3f ms\n", label, ms / repeats);
  cudaEventDestroy(start);
  cudaEventDestroy(stop);
}

int main() {
  constexpr int capacity = 16384, hidden = 896, intermediate = 4864;
  constexpr int heads = 14, kv_heads = 2, width = 64, threads = 128;
  constexpr int warps = threads / 32;
  auto x = buffer<float>(capacity * intermediate);
  auto y = buffer<float>(capacity * intermediate * 2);
  constexpr int vocab = 151936;
  auto w = buffer<BF>(hidden * vocab);
  auto ids = buffer<int>(capacity);
  auto a = buffer<__nv_bfloat16>(capacity * intermediate);
  auto b = buffer<__nv_bfloat16>(capacity * intermediate * 4);
  constexpr int kv_width = kv_heads * width, packed = hidden + 2 * kv_width;
  auto keys = buffer<BF>(capacity * kv_width);
  auto values = buffer<BF>(capacity * kv_width);
  cublasHandle_t handle;
  assert(cublasCreate(&handle) == CUBLAS_STATUS_SUCCESS);
  for (int n : {1024, 4096, capacity}) {
    printf("\n%d prompt rows, one layer\n", n);
    measure("embedding", [&] {
      gather_embedding<<<dim3(hidden/threads,n),threads>>>(
          reinterpret_cast<unsigned short *>(w),ids,reinterpret_cast<unsigned short *>(a),hidden);
    });
    auto project = [&](const char *name, int in, int out) {
      measure(name, [&] {
        tensor_linear<<<dim3(out / (32 * warps), n / 16), threads>>>(x,w,nullptr,y,n,in,out);
      });
      measure("cuBLAS BF16", [&] {
        float alpha = 1, beta = out == hidden ? 1.f : 0.f;
        assert(cublasGemmEx(handle,CUBLAS_OP_T,CUBLAS_OP_N,out,n,in,
            &alpha,w,CUDA_R_16BF,in,a,CUDA_R_16BF,in,&beta,b,CUDA_R_16BF,out,
            CUBLAS_COMPUTE_32F,CUBLAS_GEMM_DEFAULT) == CUBLAS_STATUS_SUCCESS);
      });
    };
    project("QKV", hidden, hidden + 2 * kv_heads * width);
    project("O", hidden, hidden);
    project("gate/up", hidden, intermediate * 2);
    project("down", intermediate, hidden);
    measure("BF16 RMSNorm", [&] { norm_bf<<<n/warps,threads>>>(a,w,b,n,hidden,1e-6); });
    measure("QKV bias", [&] { bias_bf<<<n*packed/threads,threads>>>(b,w,packed,n*packed); });
    measure("QKV unpack", [&] {
      split_bf<<<n*packed/threads,threads>>>(b,a,n,packed,hidden,kv_width);
    });
    BF *k = a + n * hidden;
    constexpr double theta = 1000000.;
    measure("RoPE Q+K", [&] {
      rope<<<n*hidden/2/threads,threads>>>(a,0,n,heads,width,theta,nullptr);
      rope<<<n*kv_width/2/threads,threads>>>(k,0,n,kv_heads,width,theta,nullptr);
    });
    measure("cache append", [&] {
      size_t bytes = n * kv_width * sizeof(BF);
      assert(cudaMemcpyAsync(keys,k,bytes,cudaMemcpyDeviceToDevice) == cudaSuccess);
      assert(cudaMemcpyAsync(values,k+n*kv_width,bytes,cudaMemcpyDeviceToDevice) == cudaSuccess);
    });
    measure("decode attention", [&] {
      decode_attention<<<heads,1024>>>(a,keys,values,b,n-1,1,heads,kv_heads,width,nullptr);
    });
    measure("attention", [&] {
      flash_attention<<<n / query_rows * heads,threads>>>(a,keys,values,b,0,n,heads,kv_heads,width);
    });
    measure("RMSNorm", [&] { rms_norm<<<n/warps,threads>>>(x,w,y,n,hidden,1e-6); });
    measure("residual", [&] { add_residual<<<n*hidden/threads,threads>>>(x,y,n*hidden); });
    measure("unpack gate/up", [&] {
      split_planes<<<n*intermediate*2/threads,threads>>>(y,(float*)b,n,intermediate*2,intermediate,intermediate);
    });
    measure("SwiGLU", [&] { swiglu<<<n*intermediate/threads,threads>>>(x,y,n*intermediate); });
    measure("fused BF16 SwiGLU", [&] { gated_bf<<<n*intermediate/threads,threads>>>(b,nullptr,a,intermediate,n*intermediate); });
  }
  printf("\nOne decode layer, excluding attention\n");
  auto vector = [&](const char *name, int in, int out) {
    measure(name, [&] {
      vector_bf<<<out/warps,threads>>>(a,w,out == packed ? w : nullptr,b,in,out,out == hidden);
    });
  };
  vector("QKV", hidden, packed);
  vector("O", hidden, hidden);
  vector("gate/up", hidden, intermediate * 2);
  vector("down", intermediate, hidden);

  printf("\nOnce per prediction\n");
  measure("logits", [&] {
    bf16_to_float<<<hidden/threads,threads>>>(a,x,hidden);
    linear<<<vocab/warps,threads>>>(x,w,nullptr,y,1,hidden,vocab);
  });
  measure("greedy selection", [&] {
    finalists<<<threads,threads>>>(y,ids,vocab);
    argmax<<<1,threads>>>(y,ids);
  });
  cublasDestroy(handle);
  cudaFree(ids);
  cudaFree(keys);
  cudaFree(values);
  cudaFree(b);
  cudaFree(a);
  cudaFree(w);
  cudaFree(y);
  cudaFree(x);
}
