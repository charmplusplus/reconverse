// Device regions within the owner's process: the device operations, each
// PE's batches of device copy completions, and the mock operations. See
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

// A batch's completion is recorded at this many copies (design 8.2, A.4.6).
constexpr size_t kBatchMax = 256;

// Copies issued on one stream of one device whose completion is recorded
// together. The NULL stream is a different stream on each device.
struct Batch {
  void *stream;
  int dev; // the stream's device, as copyAsync returned it
  std::vector<DeviceCopy> copies;
};

// This PE's open batch, its batches whose completion has not run, and the
// batches kept for reuse.
thread_local Batch *t_open = nullptr;
thread_local int t_outstanding = 0; // the open batch and those recorded
thread_local std::vector<Batch *> t_free;

// Contributes to each distinct line of v once, by its number of copies.
// v holds (line, put) pairs.
void contributeRuns(std::vector<std::pair<CounterLine *, bool>> &v,
                    bool checked) {
  std::sort(v.begin(), v.end());
  for (size_t i = 0; i < v.size();) {
    size_t j = i;
    while (j < v.size() && v[j] == v[i]) j++;
    contributeHere(v[i].first, (int32_t)(j - i), v[i].second ? "CmiPut"
                                                             : "CmiGet",
                   checked);
    i = j;
  }
}

// The completion of one batch, on the PE that issued it: each copy's
// region and counter are checked against its target's generations; each
// counter is decremented once by the number of the batch's puts it
// received (design 5.3 (a) with weight k), then each local counter; then
// each copy ends on its handle and registration (as putLocalDone does), and
// QD processes the copies.
void batchDone(void *arg) {
  Batch *b = static_cast<Batch *>(arg);
  std::vector<std::pair<CounterLine *, bool>> lines, locals;
  for (const DeviceCopy &c : b->copies) {
    checkLiveAtCompletion(c.handle->target, c.line, c.put ? "CmiPut" : "CmiGet");
    if (c.line != nullptr) lines.push_back({c.line, true});
    if (c.local != nullptr) locals.push_back({c.local->line, c.put});
  }
  contributeRuns(lines, true);
  contributeRuns(locals, false);
  for (const DeviceCopy &c : b->copies) {
    c.handle->inFlight.fetch_sub(1, std::memory_order_release);
    operationDone(c.rec);
  }
  qdCount(0, (int)b->copies.size());
  b->copies.clear();
  t_free.push_back(b);
  t_outstanding--;
}

// Records the completion of this PE's open batch.
void closeBatch(const CmiDeviceOps *ops) {
  Batch *b = t_open;
  t_open = nullptr;
  ops->onComplete(b->stream, b->dev, batchDone, b);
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
  return ops;
}

void deviceIssue(void *dst, const void *src, size_t bytes, void *stream,
                 const DeviceCopy &c) {
  const CmiDeviceOps *ops = deviceOps();
  // called for 0 bytes too: the table returns the stream's device
  int dev = ops->copyAsync(dst, src, bytes, stream);
  if (dev < 0)
    CmiAbort("%s: a device copy of %zu bytes from %p to %p on stream %p "
             "failed\n", c.put ? "CmiPut" : "CmiGet", bytes, src, dst, stream);
  if (t_open != nullptr && (t_open->stream != stream || t_open->dev != dev))
    closeBatch(ops);
  if (t_open == nullptr) {
    if (t_free.empty()) {
      t_open = new Batch();
    } else {
      t_open = t_free.back();
      t_free.pop_back();
    }
    t_open->stream = stream;
    t_open->dev = dev;
    t_outstanding++;
  }
  t_open->copies.push_back(c);
  if (t_open->copies.size() >= kBatchMax) closeBatch(ops);
}

} // namespace cmi_region

void CmiRegionSetDeviceOps(const CmiDeviceOps *ops) {
  if (ops == nullptr || ops->pointerDevice == nullptr ||
      ops->copyAsync == nullptr || ops->onComplete == nullptr ||
      ops->allocDevice == nullptr || ops->freeDevice == nullptr)
    CmiAbort("CmiRegionSetDeviceOps: the table needs pointerDevice, "
             "copyAsync, onComplete, allocDevice and freeDevice\n");
  const CmiDeviceOps *old = nullptr;
  if (!g_ops.compare_exchange_strong(old, ops, std::memory_order_acq_rel) &&
      old != ops)
    CmiAbort("CmiRegionSetDeviceOps: another table is installed already\n");
}

// At every scheduler iteration (CmiSchedulerPollIpc), while this PE has
// device copies outstanding: records the open batch's completion, and
// polls the table's completions; true if any ran.
bool CmiRegionDevicePoll(void) {
  if (t_outstanding == 0) return false;
  const CmiDeviceOps *ops = deviceOps();
  if (t_open != nullptr) closeBatch(ops);
  return ops->poll != nullptr && ops->poll() > 0;
}

// ---------------------------------------------------------------------------
// The mock operations: device memory is host memory from malloc, recorded
// with its device (two devices, 0 and 1). Each PE has a current device (0 at
// start; CmiDeviceOpsMockSetDevice), which copyAsync returns as the device
// of every stream, as CUDA before 12.8 does. Each PE keeps one queue of copies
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
thread_local int t_mockDev = 0;

int mockPointerDevice(const void *p) {
  uintptr_t a = (uintptr_t)p;
  std::lock_guard<std::mutex> g(g_mockLock);
  auto it = g_mockAllocs.upper_bound(a);
  if (it == g_mockAllocs.begin()) return CMI_DEVICE_NONE;
  --it;
  return a < it->first + it->second.bytes ? it->second.dev : CMI_DEVICE_NONE;
}

int mockCopyAsync(void *dst, const void *src, size_t n, void *) {
  if (n > 0) t_mock.issued.push_back(MockOp{dst, src, n, nullptr, nullptr});
  return t_mockDev;
}

void mockOnComplete(void *, int, void (*fn)(void *), void *arg) {
  t_mock.issued.push_back(MockOp{nullptr, nullptr, 0, fn, arg});
}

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

CmiDeviceOps makeMockOps() {
  CmiDeviceOps o{};
  o.pointerDevice = mockPointerDevice;
  o.copyAsync = mockCopyAsync;
  o.onComplete = mockOnComplete;
  o.allocDevice = mockAllocDevice;
  o.freeDevice = mockFreeDevice;
  o.poll = mockPoll;
  return o;
}
const CmiDeviceOps g_mockOps = makeMockOps();

} // namespace

const CmiDeviceOps *CmiDeviceOpsMock(void) { return &g_mockOps; }

void CmiDeviceOpsMockSetDevice(int dev) {
  if (dev < 0 || dev >= kMockDevices)
    CmiAbort("CmiDeviceOpsMockSetDevice: the mock has devices 0 and 1, not "
             "%d\n", dev);
  t_mockDev = dev;
}
