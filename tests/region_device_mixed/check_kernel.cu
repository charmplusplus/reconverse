// region_device_mixed's sequence case on a GPU: the origin's source written
// by a kernel on the put's stream, and the owner's check of the region by a
// kernel, so that both ends see the data as device work does (the GPUDirect
// flush is for device work, not for host reads). Compiled as CUDA, or as HIP
// (the same source, LANGUAGE HIP).

#include <cstddef>

#if defined(__HIP_PLATFORM_AMD__) || defined(__HIPCC__)
#include <hip/hip_runtime.h>
#define GPU(x) hip##x
typedef hipStream_t GpuStream;
#else
#include <cuda_runtime.h>
#define GPU(x) cuda##x
typedef cudaStream_t GpuStream;
#endif

namespace {

__global__ void fillWords(unsigned long long *p, size_t n,
                          unsigned long long v) {
  for (size_t i = blockIdx.x * (size_t)blockDim.x + threadIdx.x; i < n;
       i += (size_t)gridDim.x * blockDim.x)
    p[i] = v;
}

// out[0]: words not v; out[1]: the smallest such index; out[2]: its value
__global__ void checkWords(const unsigned long long *p, size_t n,
                           unsigned long long v, unsigned long long *out) {
  for (size_t i = blockIdx.x * (size_t)blockDim.x + threadIdx.x; i < n;
       i += (size_t)gridDim.x * blockDim.x) {
    unsigned long long w = p[i];
    if (w != v) {
      atomicAdd(&out[0], 1ull);
      if (atomicMin(&out[1], (unsigned long long)i) > i) out[2] = w;
    }
  }
}

int blocks(size_t n) {
  size_t b = (n + 255) / 256;
  return b > 1024 ? 1024 : (b < 1 ? 1 : (int)b);
}

// mapped host memory for the check's result, one per thread (the PE)
thread_local unsigned long long *t_out = nullptr, *t_outDev = nullptr;

} // namespace

extern "C" int rdmFill(void *p, size_t words, unsigned long long v,
                       void *stream) {
  fillWords<<<blocks(words), 256, 0, (GpuStream)stream>>>(
      (unsigned long long *)p, words, v);
  return GPU(GetLastError)() == GPU(Success) ? 0 : -1;
}

extern "C" long long rdmCheck(const void *p, size_t words, unsigned long long v,
                              void *stream, unsigned long long *first,
                              unsigned long long *seen) {
  if (t_out == nullptr) {
#if defined(__HIP_PLATFORM_AMD__) || defined(__HIPCC__)
    // HIP has no hipHostAllocMapped (ROCm 6.2.4)
    if (hipHostMalloc((void **)&t_out, 3 * sizeof(unsigned long long),
                      hipHostMallocMapped) != hipSuccess ||
#else
    if (cudaHostAlloc((void **)&t_out, 3 * sizeof(unsigned long long),
                      cudaHostAllocMapped) != cudaSuccess ||
#endif
        GPU(HostGetDevicePointer)((void **)&t_outDev, t_out, 0) != GPU(Success))
      return -1;
  }
  t_out[0] = 0;
  t_out[1] = ~0ull;
  t_out[2] = 0;
  checkWords<<<blocks(words), 256, 0, (GpuStream)stream>>>(
      (const unsigned long long *)p, words, v, t_outDev);
  if (GPU(GetLastError)() != GPU(Success) ||
      GPU(StreamSynchronize)((GpuStream)stream) != GPU(Success))
    return -1;
  *first = t_out[1];
  *seen = t_out[2];
  return (long long)t_out[0];
}
