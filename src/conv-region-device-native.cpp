// CmiDeviceOpsNative: device operations on the CUDA or HIP runtime, for
// Converse programs and reconverse's tests (Charm++ installs its own, on
// HAPI). A completion is an event recorded on the stream, kept in the
// calling PE's list and queried at its poll, every scheduler iteration.
// Device numbers are the process's; an event is created on the current
// device, which must be the stream's.

#include "converse_internal.h"
#include "conv-region.h"

#if CMK_CUDA || CMK_HIP

#include <cstdint>
#include <vector>

#if CMK_CUDA
#include <cuda_runtime.h>
#define GPU(x) cuda##x
typedef cudaStream_t GpuStream;
typedef cudaEvent_t GpuEvent;
typedef cudaError_t GpuError;
#else
#include <hip/hip_runtime.h>
#define GPU(x) hip##x
typedef hipStream_t GpuStream;
typedef hipEvent_t GpuEvent;
typedef hipError_t GpuError;
#endif

namespace {

struct Pending {
  GpuEvent event;
  void (*fn)(void *);
  void *arg;
};
thread_local std::vector<Pending> t_pending;

int nativePointerDevice(const void *p) {
#if CMK_CUDA
  cudaPointerAttributes a;
  if (cudaPointerGetAttributes(&a, p) != cudaSuccess) {
    (void)cudaGetLastError();
    return CMI_DEVICE_NONE;
  }
  if (a.type == cudaMemoryTypeManaged) return CMI_DEVICE_MANAGED;
  return a.type == cudaMemoryTypeDevice ? a.device : CMI_DEVICE_NONE;
#else
  hipPointerAttribute_t a;
  if (hipPointerGetAttributes(&a, p) != hipSuccess) {
    (void)hipGetLastError();
    return CMI_DEVICE_NONE;
  }
  if (a.type == hipMemoryTypeManaged) return CMI_DEVICE_MANAGED;
  return a.type == hipMemoryTypeDevice ? a.device : CMI_DEVICE_NONE;
#endif
}

int nativeCopyAsync(void *dst, const void *src, size_t n, void *stream) {
  return GPU(MemcpyAsync)(dst, src, n, GPU(MemcpyDefault), (GpuStream)stream) ==
                 GPU(Success)
             ? 0
             : 1;
}

// One batched copy where the runtime has it (CUDA 12.8 and later, not on
// the legacy stream 0); otherwise nonzero, and the caller copies one by one.
int nativeCopyBatchAsync(void **dst, const void **src, size_t *n, size_t k,
                         void *stream) {
#if CMK_CUDA && defined(CUDART_VERSION) && CUDART_VERSION >= 12080
  if (stream == nullptr) return 1;
  cudaMemcpyAttributes attr{};
  attr.srcAccessOrder = cudaMemcpySrcAccessOrderStream;
  size_t attrIdx = 0;
#if CUDART_VERSION >= 13000
  cudaError_t e = cudaMemcpyBatchAsync(dst, src, n, k, &attr, &attrIdx, 1,
                                       (cudaStream_t)stream);
#else
  size_t failIdx = 0;
  cudaError_t e = cudaMemcpyBatchAsync(dst, src, n, k, &attr, &attrIdx, 1,
                                       &failIdx, (cudaStream_t)stream);
#endif
  if (e != cudaSuccess) {
    (void)cudaGetLastError();
    return 1;
  }
  return 0;
#else
  (void)dst;
  (void)src;
  (void)n;
  (void)k;
  (void)stream;
  return 1;
#endif
}

void nativeOnComplete(void *stream, void (*fn)(void *), void *arg) {
  GpuEvent e;
  if (GPU(EventCreateWithFlags)(&e, GPU(EventDisableTiming)) != GPU(Success) ||
      GPU(EventRecord)(e, (GpuStream)stream) != GPU(Success))
    CmiAbort("regions: could not record a device event on stream %p\n",
             stream);
  t_pending.push_back(Pending{e, fn, arg});
}

int nativePoll(void) {
  std::vector<Pending> &v = t_pending;
  if (v.empty()) return 0;
  std::vector<Pending> ready;
  size_t keep = 0;
  for (size_t i = 0; i < v.size(); i++) {
    GpuError q = GPU(EventQuery)(v[i].event);
    if (q == GPU(Success)) {
      ready.push_back(v[i]);
    } else if (q == GPU(ErrorNotReady)) {
      v[keep++] = v[i];
    } else {
      CmiAbort("regions: a device event reports error %d\n", (int)q);
    }
  }
  v.resize(keep);
  // the callbacks run after the list is consistent: they may add to it
  for (const Pending &p : ready) {
    (void)GPU(EventDestroy)(p.event);
    p.fn(p.arg);
  }
  return (int)ready.size();
}

void *nativeAllocDevice(size_t n, int dev) {
  int prev = 0;
  void *p = nullptr;
  if (GPU(GetDevice)(&prev) != GPU(Success) ||
      GPU(SetDevice)(dev) != GPU(Success)) {
    (void)GPU(GetLastError)();
    return nullptr;
  }
  if (GPU(Malloc)(&p, n) != GPU(Success)) {
    (void)GPU(GetLastError)();
    p = nullptr;
  }
  (void)GPU(SetDevice)(prev);
  return p;
}

void nativeFreeDevice(void *p) { (void)GPU(Free)(p); }

void *nativeAllocPinned(size_t n) {
  void *p = nullptr;
#if CMK_CUDA
  if (cudaMallocHost(&p, n) != cudaSuccess) p = nullptr;
#else
  if (hipHostMalloc(&p, n, hipHostMallocDefault) != hipSuccess) p = nullptr;
#endif
  return p;
}

void nativeFreePinned(void *p) {
#if CMK_CUDA
  (void)cudaFreeHost(p);
#else
  (void)hipHostFree(p);
#endif
}

// IPC, the allocation base and the remote-write flush come with the
// same-host and cross-host milestones.
const CmiDeviceOps g_nativeOps = {
    nativePointerDevice, nullptr,
    nullptr,             nullptr,
    nullptr,             nativeCopyAsync,
    nativeCopyBatchAsync, nativeOnComplete,
    nullptr,             nativeAllocPinned,
    nativeFreePinned,    nativeAllocDevice,
    nativeFreeDevice,    nativePoll};

} // namespace

const CmiDeviceOps *CmiDeviceOpsNative(void) { return &g_nativeOps; }

#else

const CmiDeviceOps *CmiDeviceOpsNative(void) { return nullptr; }

#endif
