// CmiDeviceOpsNative: device operations on the CUDA or HIP runtime, for
// Converse programs and reconverse's tests (Charm++ installs its own, on
// HAPI). A completion is an event, from a per-PE pool per device, recorded
// on the stream's device and queued in the calling PE's FIFO for that stream
// and device; the poll queries the oldest event of each FIFO. The same-host
// members are the legacy IPC calls. See doc/internals/persistent-family.md,
// "Device memory".

#include "converse_internal.h"
#include "conv-region.h"

#if CMK_CUDA || CMK_HIP

#include <atomic>
#include <cstdint>
#include <cstring>
#include <deque>
#include <mutex>
#include <unordered_map>
#include <utility>
#include <vector>

#if CMK_CUDA
#include <cuda.h>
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

// This PE's runtime streams (runtimeStream), by device; null where not made.
thread_local std::vector<GpuStream> t_runtimeStreams;

// The device of stream: a runtime stream's, the runtime's answer where it
// has one, else the current device.
int streamDevice(void *stream) {
  for (size_t d = 0; stream != nullptr && d < t_runtimeStreams.size(); d++)
    if ((void *)t_runtimeStreams[d] == stream) return (int)d;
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

#if CMK_CUDA
static_assert(sizeof(cudaIpcMemHandle_t) <= CMI_TARGET_DEVHANDLE_BYTES,
              "an IPC handle fits a target's devHandle");
#else
static_assert(sizeof(hipIpcMemHandle_t) <= CMI_TARGET_DEVHANDLE_BYTES,
              "an IPC handle fits a target's devHandle");
#endif

int nativeAllocationBase(const void *p, uintptr_t *base, size_t *bytes) {
#if CMK_CUDA
  // the driver API, which the runtime has no call for, needs a current
  // context: cudaSetDevice makes the pointer's device's primary one current
  cudaPointerAttributes a;
  int prev = 0;
  if (cudaPointerGetAttributes(&a, p) != cudaSuccess ||
      a.type != cudaMemoryTypeDevice || cudaGetDevice(&prev) != cudaSuccess ||
      cudaSetDevice(a.device) != cudaSuccess) {
    (void)cudaGetLastError();
    return -1;
  }
  CUdeviceptr b = 0;
  size_t n = 0;
  CUresult r = cuMemGetAddressRange(&b, &n, (CUdeviceptr)(uintptr_t)p);
  (void)cudaSetDevice(prev);
  if (r != CUDA_SUCCESS) return -1;
  *base = (uintptr_t)b;
  *bytes = n;
#else
  hipDeviceptr_t b = nullptr;
  size_t n = 0;
  if (hipMemGetAddressRange(&b, &n, (hipDeviceptr_t)p) != hipSuccess) {
    (void)hipGetLastError();
    return -1;
  }
  *base = (uintptr_t)b;
  *bytes = n;
#endif
  return 0;
}

// The handle of the allocation at allocBase. HIP is given the base, never an
// interior pointer (doc/internals/persistent-family.md, "Device memory").
// h is zeroed first: the vendor may leave bytes of the handle unwritten, and
// the origin keys its mappings on all of the handle's bytes.
int nativeIpcGetHandle(void *handle64, const void *allocBase) {
#if CMK_CUDA
  cudaIpcMemHandle_t h;
  memset(&h, 0, sizeof(h));
  if (cudaIpcGetMemHandle(&h, const_cast<void *>(allocBase)) != cudaSuccess) {
    (void)cudaGetLastError();
    return -1;
  }
#else
  hipIpcMemHandle_t h;
  memset(&h, 0, sizeof(h));
  if (hipIpcGetMemHandle(&h, const_cast<void *>(allocBase)) != hipSuccess) {
    (void)hipGetLastError();
    return -1;
  }
#endif
  memcpy(handle64, &h, sizeof(h));
  return 0;
}

// The device that was current at each open, by mapped base, for the close.
// The PEs of a process share it.
std::mutex g_ipcDevLock;
std::unordered_map<void *, int> g_ipcDev;

void *nativeIpcOpen(const void *handle64) {
  void *p = nullptr;
  int dev = -1;
  if (GPU(GetDevice)(&dev) != GPU(Success)) {
    (void)GPU(GetLastError)();
    dev = -1;
  }
#if CMK_CUDA
  cudaIpcMemHandle_t h;
  memcpy(&h, handle64, sizeof(h));
  if (cudaIpcOpenMemHandle(&p, h, cudaIpcMemLazyEnablePeerAccess) !=
      cudaSuccess) {
    (void)cudaGetLastError();
    return nullptr;
  }
#else
  hipIpcMemHandle_t h;
  memcpy(&h, handle64, sizeof(h));
  if (hipIpcOpenMemHandle(&p, h, hipIpcMemLazyEnablePeerAccess) !=
      hipSuccess) {
    (void)hipGetLastError();
    return nullptr;
  }
#endif
  std::lock_guard<std::mutex> g(g_ipcDevLock);
  g_ipcDev[p] = dev;
  return p;
}

// The device the close runs on: the one current at the open, recorded by
// nativeIpcOpen and erased here before the close (after it, another PE's
// open may return the same base); for a base it did not record, the one
// the runtime reports for the pointer; -1 if neither is known.
int ipcCloseDevice(void *mapped) {
  {
    std::lock_guard<std::mutex> g(g_ipcDevLock);
    auto it = g_ipcDev.find(mapped);
    if (it != g_ipcDev.end()) {
      int dev = it->second;
      g_ipcDev.erase(it);
      return dev;
    }
  }
#if CMK_CUDA
  cudaPointerAttributes a;
  if (cudaPointerGetAttributes(&a, mapped) == cudaSuccess) return a.device;
  (void)cudaGetLastError();
#else
  hipPointerAttribute_t a;
  if (hipPointerGetAttributes(&a, mapped) == hipSuccess) return a.device;
  (void)hipGetLastError();
#endif
  return -1;
}

// The close runs with the device of the open current: the PE that closes a
// mapping need not be the one that opened it, and its current device may
// be another. Where that device is not known, the close runs on the current
// device. The previous device is made current again after, as in
// nativeAllocationBase. A failed close should not happen; it is printed
// every time (the Delta and Frontier scripts fail a run that prints it).
void nativeIpcClose(void *mapped) {
  int dev = ipcCloseDevice(mapped);
  int prev = -1;
  bool switched = false;
  if (dev >= 0 && GPU(GetDevice)(&prev) == GPU(Success) && prev != dev) {
    if (GPU(SetDevice)(dev) == GPU(Success))
      switched = true;
    else
      (void)GPU(GetLastError)();
  }
  GpuError e = GPU(IpcCloseMemHandle)(mapped);
  int d = -1;
  if (e != GPU(Success)) {
    (void)GPU(GetLastError)();
    (void)GPU(GetDevice)(&d);
  }
  if (switched) (void)GPU(SetDevice)(prev);
  if (e == GPU(Success)) return;
  CmiPrintf("regions: an IPC close failed on PE %d (device %d): %s\n",
            CmiMyPe(), d, GPU(GetErrorString)(e));
}

// 64-bit FNV-1a of the device's UUID, kept per device: the properties call
// costs about a millisecond.
constexpr int kKeyCache = 64;
std::atomic<uint64_t> g_keys[kKeyCache];

uint64_t nativeDeviceKey(int dev) {
  if (dev < 0) return 0;
  if (dev < kKeyCache) {
    uint64_t k = g_keys[dev].load(std::memory_order_relaxed);
    if (k != 0) return k;
  }
  unsigned char uuid[16];
#if CMK_CUDA
  cudaDeviceProp prop;
  if (cudaGetDeviceProperties(&prop, dev) != cudaSuccess) {
    (void)cudaGetLastError();
    return 0;
  }
  memcpy(uuid, prop.uuid.bytes, sizeof(uuid));
#else
  hipDevice_t d;
  hipUUID u;
  if (hipDeviceGet(&d, dev) != hipSuccess || hipDeviceGetUuid(&u, d) != hipSuccess) {
    (void)hipGetLastError();
    return 0;
  }
  memcpy(uuid, u.bytes, sizeof(uuid));
#endif
  uint64_t h = 0xcbf29ce484222325ull;
  for (unsigned char b : uuid) h = (h ^ b) * 0x100000001b3ull;
  if (h == 0) h = 1;
  if (dev < kKeyCache) g_keys[dev].store(h, std::memory_order_relaxed);
  return h;
}

int nativeNumDevices(void) {
  int n = 0;
  if (GPU(GetDeviceCount)(&n) != GPU(Success)) {
    (void)GPU(GetLastError)();
    return 0;
  }
  return n;
}

#if CMK_CUDA && defined(CUDART_VERSION) && CUDART_VERSION >= 11030
// Per device: 0 not asked yet, 1 the device orders the NIC's writes for its
// own work (no flush), 2 it does not (flush). Devices past the table flush.
std::atomic<int8_t> g_flushNeeded[kKeyCache];

// cudaDeviceFlushGPUDirectRDMAWrites on dev, made current for the call,
// unless the device reports cudaGPUDirectRDMAWritesOrderingOwner or more.
void nativeFlushRemoteWrites(int dev) {
  if (dev < 0) return;
  int8_t need = dev < kKeyCache
                    ? g_flushNeeded[dev].load(std::memory_order_relaxed)
                    : 2;
  if (need == 0) {
    int order = 0;
    if (cudaDeviceGetAttribute(&order, cudaDevAttrGPUDirectRDMAWritesOrdering,
                               dev) != cudaSuccess) {
      (void)cudaGetLastError();
      order = cudaGPUDirectRDMAWritesOrderingNone;
    }
    need = order >= cudaGPUDirectRDMAWritesOrderingOwner ? 1 : 2;
    g_flushNeeded[dev].store(need, std::memory_order_relaxed);
  }
  if (need == 1) return;
  int cur = currentDevice();
  if (cur != dev && cudaSetDevice(dev) != cudaSuccess)
    CmiAbort("regions: could not make device %d current for the GPUDirect "
             "flush\n", dev);
  cudaError_t e = cudaDeviceFlushGPUDirectRDMAWrites(
      cudaFlushGPUDirectRDMAWritesTargetCurrentDevice,
      cudaFlushGPUDirectRDMAWritesToOwner);
  if (cur != dev) (void)cudaSetDevice(cur);
  if (e != cudaSuccess)
    CmiAbort("regions: cudaDeviceFlushGPUDirectRDMAWrites on device %d: %s\n",
             dev, cudaGetErrorString(e));
}
#endif

// The driver's buffer id, unique per allocation for the life of the process.
int nativeAllocationId(const void *p, uint64_t *id) {
#if CMK_CUDA
  unsigned long long v = 0;
  if (cuPointerGetAttribute(&v, CU_POINTER_ATTRIBUTE_BUFFER_ID,
                            (CUdeviceptr)(uintptr_t)p) != CUDA_SUCCESS)
    return -1;
  *id = (uint64_t)v;
#else
  unsigned long long v = 0;
  if (hipPointerGetAttribute(&v, HIP_POINTER_ATTRIBUTE_BUFFER_ID,
                             (hipDeviceptr_t)const_cast<void *>(p)) !=
      hipSuccess) {
    (void)hipGetLastError();
    return -1;
  }
  *id = (uint64_t)v;
#endif
  return 0;
}

// Portable: page-locked for every device of the process, since its PEs,
// on any device, share the staging pool.
void *nativeAllocPinned(size_t n) {
  void *p = nullptr;
#if CMK_CUDA
  if (cudaHostAlloc(&p, n, cudaHostAllocPortable) != cudaSuccess) {
#else
  if (hipHostMalloc(&p, n, hipHostMallocPortable) != hipSuccess) {
#endif
    (void)GPU(GetLastError)();
    return nullptr;
  }
  return p;
}

void nativeFreePinned(void *p) {
#if CMK_CUDA
  (void)cudaFreeHost(p);
#else
  (void)hipHostFree(p);
#endif
}

// A non-blocking stream of dev per PE, made on first use with dev current.
void *nativeRuntimeStream(int dev) {
  if (dev < 0) return nullptr;
  if ((int)t_runtimeStreams.size() <= dev) t_runtimeStreams.resize(dev + 1);
  if (t_runtimeStreams[dev] != nullptr) return (void *)t_runtimeStreams[dev];
  int cur = currentDevice();
  if (cur != dev && GPU(SetDevice)(dev) != GPU(Success))
    CmiAbort("regions: could not make device %d current\n", dev);
  GpuStream s;
  if (GPU(StreamCreateWithFlags)(&s, GPU(StreamNonBlocking)) != GPU(Success))
    CmiAbort("regions: could not create a stream on device %d\n", dev);
  if (cur != dev) (void)GPU(SetDevice)(cur);
  t_runtimeStreams[dev] = s;
  return (void *)s;
}

CmiDeviceOps makeNativeOps() {
  CmiDeviceOps o{};
  o.pointerDevice = nativePointerDevice;
  o.copyAsync = nativeCopyAsync;
  o.onComplete = nativeOnComplete;
  o.allocDevice = nativeAllocDevice;
  o.freeDevice = nativeFreeDevice;
  o.poll = nativePoll;
  o.allocationBase = nativeAllocationBase;
  o.ipcGetHandle = nativeIpcGetHandle;
  o.ipcOpen = nativeIpcOpen;
  o.ipcClose = nativeIpcClose;
  o.deviceKey = nativeDeviceKey;
  o.numDevices = nativeNumDevices;
  // HIP: no flush. The switch: set a HIP flush here once G0's E1 and E2
  // kernel checks on MI250X say one is needed (doc/internals/
  // persistent-family.md, "The GPUDirect flush").
#if CMK_CUDA && defined(CUDART_VERSION) && CUDART_VERSION >= 11030
  o.flushRemoteWrites = nativeFlushRemoteWrites;
#endif
  o.allocationId = nativeAllocationId;
  o.allocPinned = nativeAllocPinned;
  o.freePinned = nativeFreePinned;
  o.runtimeStream = nativeRuntimeStream;
  return o;
}
const CmiDeviceOps g_nativeOps = makeNativeOps();

} // namespace

const CmiDeviceOps *CmiDeviceOpsNative(void) { return &g_nativeOps; }

#else

const CmiDeviceOps *CmiDeviceOpsNative(void) { return nullptr; }

#endif
