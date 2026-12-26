// Device regions: the device operations, each PE's batches of device copy
// completions, the process's IPC mappings of host peers' device memory, and
// the mock operations. See doc/internals/persistent-family.md, "Device
// memory"; design references are to charm's doc/persistent-family-design.md
// (section 8).

#include <algorithm>
#include <iterator>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <utility>
#include <vector>

#ifndef _WIN32
#include <unistd.h>
#endif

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

// The same for host peers' lines, through the owner's area: one decrement
// of weight k per line, and one push onto the owner PE's fired list when it
// completes the round. v holds (line, handle) pairs; a line's handles all
// name the same counter and owner PE.
void contributePeerRuns(std::vector<std::pair<CounterLine *, CmiAttachmentRec *>> &v) {
  std::sort(v.begin(), v.end());
  for (size_t i = 0; i < v.size();) {
    size_t j = i;
    while (j < v.size() && v[j].first == v[i].first) j++;
    contributePeerK(v[i].first, (int32_t)(j - i), v[i].second->peerFired,
                    v[i].second->target, "CmiPut");
    i = j;
  }
}

// The completion of one batch, on the PE that issued it: each entry of
// another kind (a network transfer, a staged transfer's step, a copy of the
// layer above) goes on (deviceEntryDone), in the batch's order, and is ended
// there or later; each copy's region and counter are checked against its
// target's generations (a host peer's through the owner's area); each
// counter is decremented once by the number of the batch's puts it received
// (design 5.3 (a) and (b) with weight k), and each host peer's region slot
// counts its puts without a counter;
// then each local counter; then each copy ends on its handle and
// registration (as putLocalDone does), and QD processes the copies.
void batchDone(void *arg) {
  Batch *b = static_cast<Batch *>(arg);
  std::vector<std::pair<CounterLine *, bool>> lines, locals;
  std::vector<std::pair<CounterLine *, CmiAttachmentRec *>> peerLines;
  std::vector<RegionSlot *> peerSlots;
  for (const DeviceCopy &c : b->copies) {
    if (c.kind != kDeviceCopy) {
      deviceEntryDone(c);
      continue;
    }
    checkLiveAtCompletion(c.handle->target, c.line,
                          c.peer ? c.handle->peerSlot : nullptr,
                          c.put ? "CmiPut" : "CmiGet");
    if (c.line != nullptr) {
      if (c.peer) peerLines.push_back({c.line, c.handle});
      else lines.push_back({c.line, true});
    } else if (c.peer && c.put) {
      peerSlots.push_back(c.handle->peerSlot);
    }
    if (c.local != nullptr) locals.push_back({c.local->line, c.put});
  }
  contributeRuns(lines, true);
  contributePeerRuns(peerLines);
  std::sort(peerSlots.begin(), peerSlots.end());
  for (size_t i = 0; i < peerSlots.size();) {
    size_t j = i;
    while (j < peerSlots.size() && peerSlots[j] == peerSlots[i]) j++;
    peerSlots[i]->landed.fetch_add(j - i, std::memory_order_release);
    i = j;
  }
  contributeRuns(locals, false);
  for (const DeviceCopy &c : b->copies) {
    if (c.kind != kDeviceCopy) continue; // ended by deviceEntryDone or later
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

int deviceIssue(void *dst, const void *src, size_t bytes, void *stream,
                const DeviceCopy &c) {
  qdCount(1, 0); // the batch entry, processed at the batch's completion
  const CmiDeviceOps *ops = deviceOps();
  // called for 0 bytes too: the table returns the stream's device
  int dev = ops->copyAsync(dst, src, bytes, stream);
  if (dev < 0)
    CmiAbort("%s: a device copy of %zu bytes from %p to %p on stream %p "
             "failed\n",
             c.kind == kNotify ? "CmiDeviceCopyNotify" : c.put ? "CmiPut" : "CmiGet",
             bytes, src, dst, stream);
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
  return dev;
}

} // namespace cmi_region

int CmiDeviceCopyNotify(void *dst, const void *src, size_t n, void *stream,
                        void (*fn)(void *), void *arg) {
  needDeviceOps("CmiDeviceCopyNotify");
  if (fn == nullptr) CmiAbort("CmiDeviceCopyNotify: fn is NULL\n");
  DeviceCopy c{};
  c.kind = kNotify;
  c.net = arg;
  c.notify = fn;
  return deviceIssue(dst, src, n, stream, c);
}

// ---------------------------------------------------------------------------
// The process's pinned buffers for staging through host memory (doc/
// internals/persistent-family.md, "Staging through host memory"), shared by
// its PEs under a lock: by power-of-two size class from 4 KiB, kept for
// reuse while at most kStagingKeep bytes of them are unused; to keep a
// released buffer, the unused buffers of the classes least recently used
// are freed first. allocPinned and freePinned run outside the lock.

namespace {

constexpr int kStagingMinClass = 12;
constexpr size_t kStagingKeep = (size_t)64 << 20;
struct StagingPool {
  std::mutex lock;
  std::vector<void *> unused[64];
  uint64_t used[64] = {}; // each class's last acquire or release (tick)
  uint64_t tick = 0;
  size_t kept = 0; // bytes in unused
};
StagingPool g_staging;

int stagingClass(size_t n) {
  int k = kStagingMinClass;
  while (((size_t)1 << k) < n) k++;
  return k;
}

} // namespace

namespace cmi_region {

void *stagingAcquire(size_t n, const char *call) {
  StagingPool &s = g_staging;
  int k = stagingClass(n);
  {
    std::lock_guard<std::mutex> g(s.lock);
    s.used[k] = ++s.tick;
    std::vector<void *> &v = s.unused[k];
    if (!v.empty()) {
      void *p = v.back();
      v.pop_back();
      s.kept -= (size_t)1 << k;
      return p;
    }
  }
  void *p = deviceOps()->allocPinned((size_t)1 << k);
  if (p == nullptr)
    CmiAbort("%s: could not allocate %zu bytes of pinned host memory to stage "
             "a device transfer through\n", call, (size_t)1 << k);
  return p;
}

void stagingRelease(void *p, size_t n) {
  StagingPool &s = g_staging;
  int k = stagingClass(n);
  size_t b = (size_t)1 << k;
  std::vector<void *> drop; // freed after the lock
  {
    std::lock_guard<std::mutex> g(s.lock);
    s.used[k] = ++s.tick;
    // p fits only if this class's unused buffers leave room for it
    if (b * (s.unused[k].size() + 1) > kStagingKeep) {
      drop.push_back(p);
    } else {
      // free the other classes' unused buffers, least recently used first
      while (s.kept + b > kStagingKeep) {
        int j = -1;
        for (int i = kStagingMinClass; i < 64; i++)
          if (i != k && !s.unused[i].empty() &&
              (j < 0 || s.used[i] < s.used[j]))
            j = i;
        drop.push_back(s.unused[j].back());
        s.unused[j].pop_back();
        s.kept -= (size_t)1 << j;
      }
      s.unused[k].push_back(p);
      s.kept += b;
    }
  }
  for (void *q : drop) deviceOps()->freePinned(q);
}

} // namespace cmi_region

void *CmiDeviceStagingAcquire(size_t n) {
  needDeviceOps("CmiDeviceStagingAcquire");
  return stagingAcquire(n, "CmiDeviceStagingAcquire");
}

void CmiDeviceStagingRelease(void *p, size_t n) {
  if (p != nullptr) stagingRelease(p, n);
}

void CmiRegionSetDeviceOps(const CmiDeviceOps *ops) {
  if (ops == nullptr || ops->pointerDevice == nullptr ||
      ops->copyAsync == nullptr || ops->onComplete == nullptr ||
      ops->allocDevice == nullptr || ops->freeDevice == nullptr ||
      ops->allocPinned == nullptr || ops->freePinned == nullptr ||
      ops->runtimeStream == nullptr)
    CmiAbort("CmiRegionSetDeviceOps: the table needs pointerDevice, "
             "copyAsync, onComplete, allocDevice, freeDevice, allocPinned, "
             "freePinned and runtimeStream\n");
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
// The process's IPC mappings of host peers' device allocations, keyed by the
// owner process and allocation and by the handle itself: an allocation freed
// and allocated again at the same address has another handle, and an open
// mapping of the old one would still reach the old memory (G0's E5). All
// calls are made under the attach table lock (conv-region-attach.cpp), which
// also keeps two PEs from opening one handle at once.

namespace cmi_region {

struct IpcKey {
  int32_t ownerNode;
  uint32_t ownerPid;
  uint64_t allocBase; // in the owner's process
  uint8_t handle[CMI_TARGET_DEVHANDLE_BYTES];
  bool operator<(const IpcKey &o) const {
    return memcmp(this, &o, sizeof(IpcKey)) < 0;
  }
};
static_assert(sizeof(IpcKey) == 16 + CMI_TARGET_DEVHANDLE_BYTES,
              "no padding in IpcKey, which memcmp compares");

struct IpcMapping {
  char *mapped;
  int refs;
  IpcKey key; // its entry in g_ipcTable
};

} // namespace cmi_region

namespace {

std::map<cmi_region::IpcKey, cmi_region::IpcMapping *> *g_ipcTable = nullptr;
std::atomic<int> g_ipcMappings{0};

} // namespace

namespace cmi_region {

IpcMapping *ipcAcquire(const CmiTarget &t, const char **why) {
  if (g_ipcTable == nullptr) g_ipcTable = new std::map<IpcKey, IpcMapping *>();
  IpcKey k;
  memset(&k, 0, sizeof(k));
  k.ownerNode = t.ownerNode;
  k.ownerPid = t.ownerPid;
  k.allocBase = t.pieceAddr - t.pieceDisp - t.devOffset;
  memcpy(k.handle, t.devHandle, sizeof(k.handle));
  auto it = g_ipcTable->find(k);
  if (it != g_ipcTable->end()) {
    it->second->refs++;
    return it->second;
  }
  void *p = deviceOps()->ipcOpen(t.devHandle);
  if (p == nullptr) {
    *why = "the IPC open of the owner's allocation failed";
    return nullptr;
  }
  auto *m = new IpcMapping{static_cast<char *>(p), 1, k};
  (*g_ipcTable)[k] = m;
  g_ipcMappings.fetch_add(1, std::memory_order_relaxed);
  return m;
}

void ipcRelease(IpcMapping *m) {
  if (--m->refs > 0) return;
  g_ipcTable->erase(m->key);
  deviceOps()->ipcClose(m->mapped);
  delete m;
  g_ipcMappings.fetch_sub(1, std::memory_order_relaxed);
}

char *ipcMapped(const IpcMapping *m) { return m->mapped; }

} // namespace cmi_region

int CmiRegionDeviceIpcMappings(void) {
  return g_ipcMappings.load(std::memory_order_relaxed);
}

// ---------------------------------------------------------------------------
// The process's network registrations of device sources and destinations
// (doc/internals/persistent-family.md, "The registration cache"): one per
// allocation, keyed by its base and checked against its allocation id at
// every lookup. An entry leaves the table only with nothing in flight, and
// is deregistered by the lookup that removes it, on a PE.

namespace cmi_region {

struct SourceReg {
  uintptr_t base;
  size_t bytes;
  uint64_t id;
  comm_backend::mr_t mr;
  int inFlight; // transfers issued and not locally complete
  uint64_t lastUse;
  bool refused; // the network refused to register it: transfers stage
};

} // namespace cmi_region

namespace {

std::atomic<bool> g_unregWarned{false};
// device allocations whose registration the network refused, and their notice
int g_sourceRefusals = 0; // under g_regLock
std::atomic<bool> g_sourceRefusedWarned{false};

// No registration for [p, p + bytes): true for host memory (the backend
// registers it for the transfer); false for device memory, with one
// notice per process.
bool unregistered(const CmiDeviceOps *ops, const void *p, size_t bytes,
                  const char *call, const char *why) {
  if (ops->pointerDevice(p) < 0) return true;
  if (!g_unregWarned.exchange(true))
    CmiError("Reconverse> regions: %s from process %d: device memory at %p "
             "(%zu bytes) cannot be registered with the network: %s; such "
             "device puts and gets to another process return "
             "CMI_REGION_EUNSUPPORTED\n", call, CmiMyNode(), p, bytes, why);
  return false;
}

std::mutex g_regLock;
std::map<uintptr_t, SourceReg *> g_regs; // by base
uint64_t g_regClock = 0;
size_t g_regMax = 1024; // +region_device_reg_cache
bool g_deviceIpc = true; // +region_device_ipc

// Takes e, an entry of a freed allocation, out of the table; dead collects
// it for deregistration. Under g_regLock.
void regRemoveFreed(SourceReg *e, std::vector<SourceReg *> &dead) {
  if (e->inFlight > 0)
    CmiAbort("CmiPut/CmiGet: the device allocation at %p (%zu bytes) was "
             "freed while %d device puts from it or gets into it to another "
             "process were in flight; a device put's source and a device "
             "get's destination must stay allocated until local's decrement, "
             "or, without local, until CmiAttachmentInFlight(a) is 0 "
             "(conv-region.h, CmiPut)\n",
             (void *)e->base, e->bytes, e->inFlight);
  g_regs.erase(e->base);
  dead.push_back(e);
}

} // namespace

namespace cmi_region {

bool sourceAcquire(const void *p, size_t bytes, const char *call,
                   const void *rkey, SourceReg **reg, comm_backend::mr_t *mr,
                   bool *refused) {
  *reg = nullptr;
  *mr = comm_backend::MR_NULL;
  *refused = false;
  const CmiDeviceOps *ops = deviceOps();
  uint64_t id = 0;
  if (ops->allocationId(p, &id) != 0)
    return unregistered(ops, p, bytes, call,
                        "the device operations' allocationId failed for it");
  const char *why = nullptr;
  uintptr_t a = (uintptr_t)p;
  std::vector<SourceReg *> dead;
  SourceReg *e = nullptr;
  {
    std::lock_guard<std::mutex> g(g_regLock);
    auto it = g_regs.upper_bound(a);
    if (it != g_regs.begin()) {
      SourceReg *c = std::prev(it)->second;
      if (a - c->base < c->bytes) {
        if (c->id != id) regRemoveFreed(c, dead); // another allocation now
        else if (bytes > c->bytes - (a - c->base))
          why = "it runs past the end of its allocation";
        else e = c;
      }
    }
    if (e == nullptr && why == nullptr) {
      uintptr_t base = 0;
      size_t n = 0;
      if (ops->allocationBase(p, &base, &n) != 0) {
        why = "the device operations' allocationBase failed for it";
      } else if (a < base || a - base > n || bytes > n - (a - base)) {
        why = "it runs past the end of its allocation";
      } else {
        // entries over this allocation's range are of freed allocations
        for (auto o = g_regs.lower_bound(base);
             o != g_regs.end() && o->first < base + n;)
          regRemoveFreed((o++)->second, dead);
        e = new SourceReg{base, n, id,
                          comm_backend::registerMemory((void *)base, n), 0, 0,
                          false};
        g_regs[base] = e;
        while (g_regs.size() > g_regMax) {
          SourceReg *lru = nullptr;
          for (auto &kv : g_regs)
            if (kv.second != e && kv.second->inFlight == 0 &&
                (lru == nullptr || kv.second->lastUse < lru->lastUse))
              lru = kv.second;
          if (lru == nullptr) break; // every other entry is in flight
          g_regs.erase(lru->base);
          dead.push_back(lru);
        }
        CmiAssert(g_regs.size() <= g_regMax ||
                  std::all_of(g_regs.begin(), g_regs.end(),
                              [e](const std::pair<const uintptr_t,
                                                  SourceReg *> &kv) {
                                return kv.second == e ||
                                       kv.second->inFlight > 0;
                              }));
      }
    }
    if (e != nullptr && e->refused) {
      e->lastUse = ++g_regClock;
      *refused = true;
    } else if (e != nullptr) {
      e->inFlight++;
      e->lastUse = ++g_regClock;
      *mr = e->mr;
    }
  }
  for (SourceReg *d : dead) {
    comm_backend::deregisterMemory(d->mr);
    delete d;
  }
  if (*refused) return true;
  // registered now, on the device the transfer will use, so that a refusal
  // is known before the transfer chooses its path; one atomic load once done
  // LCI's message, written only on a refusal
  char text[comm_backend::kRegistrationErrorBytes];
  text[0] = '\0';
  if (e != nullptr &&
      !comm_backend::ensureRegisteredFor(e->mr, rkey, text, sizeof(text))) {
    uintptr_t base;
    size_t n;
    int k = 0;
    bool show = false;
    {
      std::lock_guard<std::mutex> g(g_regLock);
      e->inFlight--;
      if (!e->refused) { // one count and notice per allocation
        e->refused = true;
        k = ++g_sourceRefusals;
        show = noticeDue(g_sourceRefusedWarned);
      }
      base = e->base;
      n = e->bytes;
    }
    *refused = true;
    *mr = comm_backend::MR_NULL;
    if (show)
      CmiError("Reconverse> regions: %s from process %d: the network refused "
               "to register device memory at %p (the allocation at %p, %zu "
               "bytes): %s; device puts from it and gets into it to other "
               "processes are staged through host memory (allocation %d "
               "refused in this process)\n",
               call, CmiMyNode(), p, (void *)base, n, text, k);
    return true;
  }
  *reg = e;
  return e != nullptr || unregistered(ops, p, bytes, call, why);
}

void sourceRelease(SourceReg *e) {
  if (e == nullptr) return;
  std::lock_guard<std::mutex> g(g_regLock);
  e->inFlight--;
}

bool deviceIpcOn() { return g_deviceIpc; }

void deviceNodeInit(char **argv) {
  int n = (int)g_regMax;
  if (CmiGetArgIntDesc(argv, "+region_device_reg_cache", &n,
                       "network registrations of device sources and "
                       "destinations a process keeps (default 1024)")) {
    if (n < 1) CmiAbort("+region_device_reg_cache %d: give at least 1\n", n);
    g_regMax = (size_t)n;
  }
  char *v = nullptr;
  if (CmiGetArgStringDesc(argv, "+region_device_ipc", &v,
                          "on (default) or off: whether a device put or get "
                          "from a host peer goes through a CUDA or HIP IPC "
                          "mapping (+ipc); off, it goes through the network")) {
    if (strcmp(v, "off") == 0) g_deviceIpc = false;
    else if (strcmp(v, "on") != 0)
      CmiAbort("+region_device_ipc %s: give on or off\n", v);
  }
}

} // namespace cmi_region

// ---------------------------------------------------------------------------
// The mock operations: device memory is host memory, recorded with its
// device (two devices, 0 and 1). Each PE has a current device (0 at start;
// CmiDeviceOpsMockSetDevice), which copyAsync returns as the device of every
// stream but the runtime streams, as CUDA before 12.8 does. Each PE keeps one queue of copies and
// completions, whatever their stream, in issue order; its poll runs those
// that were queued before its previous poll, so a copy lands, and its
// completion runs, one scheduler iteration after it was issued.
// IPC, over the region arena: where the process has host peers (+ipc), device
// memory comes from its region arena; a handle names an arena range, and an
// open maps the owner's arena (conv-region-shm.cpp) and records the range as
// device memory here. Memory outside the arena has no handle, as VMM memory
// has no legacy CUDA handle. The last allocation freed outside the arena is
// kept, and the next allocation of its size returns it, as a device
// allocator's cache would: a test can allocate over a freed address.

namespace {

constexpr int kMockDevices = 2;

struct MockAlloc {
  size_t bytes;
  int dev;
  bool inArena;
  uint64_t serial; // names the allocation in its handle
  int opens;       // above 0: a range of a host peer's arena, opened here
};
std::mutex g_mockLock;
std::map<uintptr_t, MockAlloc> g_mockAllocs; // by base
uint64_t g_mockSerial = 0;
void *g_mockFreed = nullptr; // the last block freed outside the arena
size_t g_mockFreedBytes = 0;

constexpr uint32_t kMockIpcMagic = 0x4350494du; // "MIPC"
struct MockIpcHandle {
  uint32_t magic;
  int32_t ownerNode;
  uint32_t ownerPid;
  int32_t dev;
  uint64_t offset, bytes, serial; // offset in the owner's region arena
};
static_assert(sizeof(MockIpcHandle) <= CMI_TARGET_DEVHANDLE_BYTES,
              "a mock IPC handle fits a target's devHandle");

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

// The allocation holding p, or end. Under g_mockLock.
std::map<uintptr_t, MockAlloc>::iterator mockFind(const void *p) {
  uintptr_t a = (uintptr_t)p;
  auto it = g_mockAllocs.upper_bound(a);
  if (it == g_mockAllocs.begin()) return g_mockAllocs.end();
  --it;
  return a < it->first + it->second.bytes ? it : g_mockAllocs.end();
}

int mockPointerDevice(const void *p) {
  std::lock_guard<std::mutex> g(g_mockLock);
  auto it = mockFind(p);
  return it == g_mockAllocs.end() ? CMI_DEVICE_NONE : it->second.dev;
}

// runtimeStream(dev): one per device, the same for every PE
char g_mockRuntimeStreams[kMockDevices];

int mockCopyAsync(void *dst, const void *src, size_t n, void *stream) {
  if (n > 0) t_mock.issued.push_back(MockOp{dst, src, n, nullptr, nullptr});
  char *s = static_cast<char *>(stream);
  if (s >= g_mockRuntimeStreams && s < g_mockRuntimeStreams + kMockDevices)
    return (int)(s - g_mockRuntimeStreams);
  return t_mockDev;
}

void mockOnComplete(void *, int, void (*fn)(void *), void *arg) {
  t_mock.issued.push_back(MockOp{nullptr, nullptr, 0, fn, arg});
}

void *mockAllocDevice(size_t n, int dev) {
  if (dev < 0 || dev >= kMockDevices || n == 0) return nullptr;
  void *p = hostPeers() ? arenaAlloc(n) : nullptr;
  bool inArena = p != nullptr;
  std::lock_guard<std::mutex> g(g_mockLock);
  if (p == nullptr && g_mockFreed != nullptr && g_mockFreedBytes == n) {
    p = g_mockFreed;
    g_mockFreed = nullptr;
  }
  if (p == nullptr) p = malloc(n);
  if (p == nullptr) return nullptr;
  g_mockAllocs[(uintptr_t)p] = MockAlloc{n, dev, inArena, ++g_mockSerial, 0};
  return p;
}

void mockFreeDevice(void *p) {
  size_t bytes = 0;
  bool inArena = false;
  void *release = p;
  {
    std::lock_guard<std::mutex> g(g_mockLock);
    auto it = g_mockAllocs.find((uintptr_t)p);
    if (it != g_mockAllocs.end()) {
      bytes = it->second.bytes;
      inArena = it->second.inArena;
      g_mockAllocs.erase(it);
      if (!inArena) {
        release = g_mockFreed;
        g_mockFreed = p;
        g_mockFreedBytes = bytes;
      }
    }
  }
  if (inArena) arenaFree(p, bytes);
  else free(release);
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

int mockAllocationBase(const void *p, uintptr_t *base, size_t *bytes) {
  std::lock_guard<std::mutex> g(g_mockLock);
  auto it = mockFind(p);
  if (it == g_mockAllocs.end()) return -1;
  *base = it->first;
  *bytes = it->second.bytes;
  return 0;
}

int mockIpcGetHandle(void *handle64, const void *allocBase) {
  std::lock_guard<std::mutex> g(g_mockLock);
  auto it = g_mockAllocs.find((uintptr_t)allocBase);
  uint64_t off = 0;
  if (it == g_mockAllocs.end() || !it->second.inArena ||
      !arenaOffset(allocBase, &off))
    return -1;
  MockIpcHandle h{kMockIpcMagic, CmiMyNode(), processId(), it->second.dev,
                  off, it->second.bytes, it->second.serial};
  memcpy(handle64, &h, sizeof(h));
  return 0;
}

void *mockIpcOpen(const void *handle64) {
  MockIpcHandle h;
  memcpy(&h, handle64, sizeof(h));
  if (h.magic != kMockIpcMagic || h.dev < 0 || h.dev >= kMockDevices)
    return nullptr;
  char *p = peerArenaAt(h.ownerNode, h.ownerPid, h.offset, h.bytes);
  if (p == nullptr) return nullptr;
  std::lock_guard<std::mutex> g(g_mockLock);
  // an allocation freed and allocated again at the same place in the owner
  // maps to the same range of the arena here
  MockAlloc &m = g_mockAllocs[(uintptr_t)p];
  if (m.opens == 0) m = MockAlloc{(size_t)h.bytes, h.dev, false, h.serial, 0};
  m.opens++;
  return p;
}

void mockIpcClose(void *mapped) {
  std::lock_guard<std::mutex> g(g_mockLock);
  auto it = g_mockAllocs.find((uintptr_t)mapped);
  if (it != g_mockAllocs.end() && it->second.opens > 0 &&
      --it->second.opens == 0)
    g_mockAllocs.erase(it);
}

// FNV-1a of the host's name and the device number: both processes of a
// host see the same two devices.
uint64_t mockDeviceKey(int dev) {
  char host[256] = "";
#ifndef _WIN32
  gethostname(host, sizeof(host) - 1);
#endif
  uint64_t h = 0xcbf29ce484222325ull;
  for (const char *c = host; *c; c++) h = (h ^ (unsigned char)*c) * 0x100000001b3ull;
  h = (h ^ (unsigned)dev) * 0x100000001b3ull;
  return h != 0 ? h : 1;
}

int mockNumDevices(void) { return kMockDevices; }

// The mock's device memory is host memory: nothing to flush. Tests count
// the calls through a table that forwards to this one.
void mockFlushRemoteWrites(int) {}

// The allocation's serial number (an opened IPC range: the owner's).
int mockAllocationId(const void *p, uint64_t *id) {
  std::lock_guard<std::mutex> g(g_mockLock);
  auto it = mockFind(p);
  if (it == g_mockAllocs.end()) return -1;
  *id = it->second.serial;
  return 0;
}

// Pinned memory is host memory from malloc; it is not device memory.
void *mockAllocPinned(size_t n) { return malloc(n); }
void mockFreePinned(void *p) { free(p); }

void *mockRuntimeStream(int dev) {
  if (dev < 0 || dev >= kMockDevices) return nullptr;
  return &g_mockRuntimeStreams[dev];
}

CmiDeviceOps makeMockOps() {
  CmiDeviceOps o{};
  o.pointerDevice = mockPointerDevice;
  o.copyAsync = mockCopyAsync;
  o.onComplete = mockOnComplete;
  o.allocDevice = mockAllocDevice;
  o.freeDevice = mockFreeDevice;
  o.poll = mockPoll;
  o.allocationBase = mockAllocationBase;
  o.ipcGetHandle = mockIpcGetHandle;
  o.ipcOpen = mockIpcOpen;
  o.ipcClose = mockIpcClose;
  o.deviceKey = mockDeviceKey;
  o.numDevices = mockNumDevices;
  o.flushRemoteWrites = mockFlushRemoteWrites;
  o.allocationId = mockAllocationId;
  o.allocPinned = mockAllocPinned;
  o.freePinned = mockFreePinned;
  o.runtimeStream = mockRuntimeStream;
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
