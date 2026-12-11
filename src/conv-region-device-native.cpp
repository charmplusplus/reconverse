// CmiDeviceOpsNative: device operations on the CUDA or HIP runtime, for
// Converse programs and reconverse's tests (Charm++ installs its own, on
// HAPI). A completion is an event, from a per-PE pool per device, recorded
// on the stream's device and queued in the calling PE's FIFO for that stream
// and device; the poll queries the oldest event of each FIFO. See
// doc/internals/persistent-family.md, "Device memory".

#include "converse_internal.h"
#include "conv-region.h"

#if CMK_CUDA || CMK_HIP

#include <cstdint>
#include <deque>
#include <utility>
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
  int dev;
  void (*fn)(void *);
  void *arg;
};
// The completions of one stream of one device, in the order they were
// recorded. The NULL stream is a different stream on each device.
struct StreamQueue {
  void *stream;
  int dev;
  std::deque<Pending> q;
};
thread_local std::vector<StreamQueue> t_queues;
// Events for reuse, by device.
thread_local std::vector<std::vector<GpuEvent>> t_events;

int currentDevice() {
  int d = 0;
  if (GPU(GetDevice)(&d) != GPU(Success))
    CmiAbort("regions: could not read the current device\n");
  return d;
}

// The device of stream: the runtime's answer where it has one, else the
// current device.
int streamDevice(void *stream) {
#if CMK_CUDA && defined(CUDART_VERSION) && CUDART_VERSION >= 12080
  int d = 0;
  if (stream != nullptr) {
    if (cudaStreamGetDevice((cudaStream_t)stream, &d) == cudaSuccess) return d;
    (void)cudaGetLastError();
  }
#elif CMK_HIP
  hipDevice_t d = 0;
  if (stream != nullptr) {
    if (hipStreamGetDevice((hipStream_t)stream, &d) == hipSuccess)
      return (int)d;
    (void)hipGetLastError();
  }
#endif
  return currentDevice();
}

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
  if (n > 0 && GPU(MemcpyAsync)(dst, src, n, GPU(MemcpyDefault),
                                (GpuStream)stream) != GPU(Success)) {
    (void)GPU(GetLastError)();
    return -1;
  }
  return streamDevice(stream);
}

void nativeOnComplete(void *stream, int dev, void (*fn)(void *), void *arg) {
  int cur = currentDevice();
  if (cur != dev && GPU(SetDevice)(dev) != GPU(Success))
    CmiAbort("regions: could not make device %d current\n", dev);
  if ((int)t_events.size() <= dev) t_events.resize(dev + 1);
  GpuEvent e;
  if (!t_events[dev].empty()) {
    e = t_events[dev].back();
    t_events[dev].pop_back();
  } else if (GPU(EventCreateWithFlags)(&e, GPU(EventDisableTiming)) !=
             GPU(Success)) {
    CmiAbort("regions: could not create a device event on device %d\n", dev);
  }
  if (GPU(EventRecord)(e, (GpuStream)stream) != GPU(Success))
    CmiAbort("regions: could not record a device event on stream %p of "
             "device %d; was the stream destroyed before this PE's next "
             "scheduler iteration after a device CmiPut or CmiGet on it?\n",
             stream, dev);
  if (cur != dev) (void)GPU(SetDevice)(cur);
  for (StreamQueue &s : t_queues)
    if (s.stream == stream && s.dev == dev) {
      s.q.push_back(Pending{e, dev, fn, arg});
      return;
    }
  t_queues.push_back(StreamQueue{stream, dev, {Pending{e, dev, fn, arg}}});
}

int nativePoll(void) {
  std::vector<Pending> ready;
  for (size_t i = 0; i < t_queues.size();) {
    std::deque<Pending> &q = t_queues[i].q;
    while (!q.empty()) {
      GpuError r = GPU(EventQuery)(q.front().event);
      if (r == GPU(ErrorNotReady)) break;
      if (r != GPU(Success))
        CmiAbort("regions: a device event reports error %d\n", (int)r);
      ready.push_back(q.front());
      q.pop_front();
    }
    if (q.empty()) {
      t_queues[i] = std::move(t_queues.back());
      t_queues.pop_back();
    } else {
      i++;
    }
  }
  // the callbacks run after the queues are consistent: they may add to them
  for (const Pending &p : ready) {
    t_events[p.dev].push_back(p.event);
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

CmiDeviceOps makeNativeOps() {
  CmiDeviceOps o{};
  o.pointerDevice = nativePointerDevice;
  o.copyAsync = nativeCopyAsync;
  o.onComplete = nativeOnComplete;
  o.allocDevice = nativeAllocDevice;
  o.freeDevice = nativeFreeDevice;
  o.poll = nativePoll;
  return o;
}
const CmiDeviceOps g_nativeOps = makeNativeOps();

} // namespace

const CmiDeviceOps *CmiDeviceOpsNative(void) { return &g_nativeOps; }

#else

const CmiDeviceOps *CmiDeviceOpsNative(void) { return nullptr; }

#endif
