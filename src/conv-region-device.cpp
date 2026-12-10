// Device regions within the owner's process: the device operations, each
// PE's batch of device copies, and the mock operations. See
// doc/internals/persistent-family.md, "Device memory"; design references are
// to charm's doc/persistent-family-design.md (section 8).

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <utility>
#include <vector>

#include "conv-region-internal.h"

using namespace cmi_region;

namespace {

std::atomic<const CmiDeviceOps *> g_ops{nullptr};
std::atomic<bool> g_opsUsed{false}; // a device region or copy has used them

// A batch holds at most this many copies (design 8.2, A.4.6).
constexpr size_t kBatchMax = 256;

// The completion of one issued batch, on the PE that issued it: each counter
// is decremented once by the number of the batch's puts it received
// (design 5.3 (a) with weight k), then each local counter, then each
// copy ends on its handle and registration (as putLocalDone does), and QD
// processes the copies.
void batchDone(void *arg) {
  auto *b = static_cast<std::vector<DeviceCopy> *>(arg);
  std::vector<std::pair<CounterLine *, int32_t>> lines, locals;
  auto add = [](std::vector<std::pair<CounterLine *, int32_t>> &v,
                CounterLine *L) {
    for (auto &e : v)
      if (e.first == L) {
        e.second++;
        return;
      }
    v.push_back({L, 1});
  };
  for (const DeviceCopy &c : *b) {
    if (c.line != nullptr) add(lines, c.line);
    if (c.local != nullptr) add(locals, c.local->line);
  }
  for (auto &e : lines) contributeHere(e.first, e.second, "CmiPut", true);
  for (auto &e : locals) contributeHere(e.first, e.second, "CmiPut", false);
  for (const DeviceCopy &c : *b) {
    c.handle->inFlight.fetch_sub(1, std::memory_order_release);
    operationDone(c.rec);
  }
  qdCount(0, (int)b->size());
  delete b;
}

// Issues the PE's open batch: one copyBatchAsync, or one copyAsync per copy
// where the table has none or it fails, then one onComplete.
void flushBatch(PeState *ps, const CmiDeviceOps *ops) {
  if (ps->deviceBatch.empty()) return;
  auto *b = new std::vector<DeviceCopy>();
  b->swap(ps->deviceBatch);
  ps->deviceBatch.reserve(kBatchMax);
  void *stream = ps->deviceStream;
  std::vector<void *> dst;
  std::vector<const void *> src;
  std::vector<size_t> n;
  for (const DeviceCopy &c : *b) {
    if (c.bytes == 0) continue;
    dst.push_back(c.dst);
    src.push_back(c.src);
    n.push_back(c.bytes);
  }
  bool issued = dst.empty() ||
                (dst.size() > 1 && ops->copyBatchAsync != nullptr &&
                 ops->copyBatchAsync(dst.data(), src.data(), n.data(),
                                     dst.size(), stream) == 0);
  for (size_t i = 0; !issued && i < dst.size(); i++)
    if (ops->copyAsync(dst[i], src[i], n[i], stream) != 0)
      CmiAbort("regions: a device copy of %zu bytes from %p to %p failed\n",
               n[i], src[i], dst[i]);
  ops->onComplete(stream, batchDone, b);
}

} // namespace

namespace cmi_region {

const CmiDeviceOps *deviceOps() {
  return g_ops.load(std::memory_order_acquire);
}

const CmiDeviceOps *needDeviceOps(const char *call) {
  const CmiDeviceOps *ops = deviceOps();
  if (ops == nullptr)
    CmiAbort("%s: device memory and streams need device operations; call "
             "CmiRegionSetDeviceOps first\n", call);
  if (!g_opsUsed.load(std::memory_order_relaxed))
    g_opsUsed.store(true, std::memory_order_relaxed);
  return ops;
}

void deviceEnqueue(const DeviceCopy &c, void *stream) {
  PeState *ps = peState();
  if (!ps->deviceBatch.empty() && ps->deviceStream != stream)
    flushBatch(ps, deviceOps());
  ps->deviceStream = stream;
  ps->deviceBatch.push_back(c);
  if (ps->deviceBatch.size() >= kBatchMax) flushBatch(ps, deviceOps());
}

} // namespace cmi_region

void CmiRegionSetDeviceOps(const CmiDeviceOps *ops) {
  if (ops == nullptr || ops->pointerDevice == nullptr ||
      ops->copyAsync == nullptr || ops->onComplete == nullptr ||
      ops->allocDevice == nullptr || ops->freeDevice == nullptr)
    CmiAbort("CmiRegionSetDeviceOps: the table needs pointerDevice, "
             "copyAsync, onComplete, allocDevice and freeDevice\n");
  const CmiDeviceOps *old = g_ops.load(std::memory_order_acquire);
  if (old != nullptr && old != ops && g_opsUsed.load(std::memory_order_relaxed))
    CmiAbort("CmiRegionSetDeviceOps: another table is in use by device "
             "regions or copies\n");
  g_ops.store(ops, std::memory_order_release);
}

void CmiRegionDeviceFlush(void) {
  const CmiDeviceOps *ops = deviceOps();
  if (ops != nullptr) flushBatch(peState(), ops);
}

// At every scheduler iteration (CmiSchedulerPollIpc): issues the PE's open
// batch, and polls the table's completions; true if any ran.
bool CmiRegionDevicePoll(void) {
  const CmiDeviceOps *ops = deviceOps();
  if (ops == nullptr) return false;
  flushBatch(peState(), ops);
  return ops->poll != nullptr && ops->poll() > 0;
}

// ---------------------------------------------------------------------------
// The mock operations: device memory is host memory from malloc, recorded
// with its device (two devices, 0 and 1). Each PE keeps one queue of copies
// and completions, whatever their stream, in issue order; its poll runs
// those that were queued before its previous poll, so a copy lands, and its
// completion runs, one scheduler iteration after it was issued. No IPC.

namespace {

constexpr int kMockDevices = 2;

struct MockAlloc {
  size_t bytes;
  int dev;
};
std::mutex g_mockLock;
std::map<uintptr_t, MockAlloc> g_mockAllocs; // by base

struct MockOp {
  void *dst;
  const void *src;
  size_t bytes;
  void (*fn)(void *); // a completion when not null, else a copy
  void *arg;
};
struct MockPe {
  std::vector<MockOp> issued, due; // due: queued before the last poll
};
thread_local MockPe t_mock;

int mockPointerDevice(const void *p) {
  uintptr_t a = (uintptr_t)p;
  std::lock_guard<std::mutex> g(g_mockLock);
  auto it = g_mockAllocs.upper_bound(a);
  if (it == g_mockAllocs.begin()) return CMI_DEVICE_NONE;
  --it;
  return a < it->first + it->second.bytes ? it->second.dev : CMI_DEVICE_NONE;
}

int mockAllocationBase(const void *p, uintptr_t *base) {
  uintptr_t a = (uintptr_t)p;
  std::lock_guard<std::mutex> g(g_mockLock);
  auto it = g_mockAllocs.upper_bound(a);
  if (it == g_mockAllocs.begin()) return 1;
  --it;
  if (a >= it->first + it->second.bytes) return 1;
  *base = it->first;
  return 0;
}

int mockCopyAsync(void *dst, const void *src, size_t n, void *) {
  t_mock.issued.push_back(MockOp{dst, src, n, nullptr, nullptr});
  return 0;
}

int mockCopyBatchAsync(void **dst, const void **src, size_t *n, size_t k,
                       void *stream) {
  for (size_t i = 0; i < k; i++) mockCopyAsync(dst[i], src[i], n[i], stream);
  return 0;
}

void mockOnComplete(void *, void (*fn)(void *), void *arg) {
  t_mock.issued.push_back(MockOp{nullptr, nullptr, 0, fn, arg});
}

void *mockAllocPinned(size_t n) { return malloc(n); }
void mockFreePinned(void *p) { free(p); }

void *mockAllocDevice(size_t n, int dev) {
  if (dev < 0 || dev >= kMockDevices || n == 0) return nullptr;
  void *p = malloc(n);
  if (p == nullptr) return nullptr;
  std::lock_guard<std::mutex> g(g_mockLock);
  g_mockAllocs[(uintptr_t)p] = MockAlloc{n, dev};
  return p;
}

void mockFreeDevice(void *p) {
  {
    std::lock_guard<std::mutex> g(g_mockLock);
    g_mockAllocs.erase((uintptr_t)p);
  }
  free(p);
}

int mockPoll(void) {
  MockPe &m = t_mock;
  std::vector<MockOp> run;
  run.swap(m.due);
  m.due.swap(m.issued);
  int n = 0;
  for (const MockOp &op : run) {
    if (op.fn == nullptr) {
      memcpy(op.dst, op.src, op.bytes);
    } else {
      op.fn(op.arg);
      n++;
    }
  }
  return n;
}

const CmiDeviceOps g_mockOps = {
    mockPointerDevice, mockAllocationBase, nullptr, nullptr, nullptr,
    mockCopyAsync,     mockCopyBatchAsync, mockOnComplete, nullptr,
    mockAllocPinned,   mockFreePinned,     mockAllocDevice, mockFreeDevice,
    mockPoll};

} // namespace

const CmiDeviceOps *CmiDeviceOpsMock(void) { return &g_mockOps; }
