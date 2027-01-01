// One thread per output sample. The host supplies a causal, unpadded FIR.
extern "C" __global__ void ddsp_fir(const double *x, const double *taps,
                                    double *out, int samples, int length) {
  int i = blockIdx.x * blockDim.x + threadIdx.x;
  if (i >= samples) {
    return;
  }

  double sum = 0.;
  for (int k = 0; k < length && k <= i; ++k) {
    sum += taps[k] * x[i - k];
  }
  out[i] = sum;
}
