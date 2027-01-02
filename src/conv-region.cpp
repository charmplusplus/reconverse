// Regions, counters and targets, and the data paths within a process.
// See doc/internals/persistent-family.md; design references are to
// charm's doc/persistent-family-design.md.

#include <algorithm>
#include <climits>
#include <cstdint>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>

#include "conv-rdma.h"
#include "conv-region-internal.h"

// convcore.cpp: frees a message once the backend has sent it
void CommLocalHandler(comm_backend::Status status);

using namespace cmi_region;

namespace {

// The sentence design 11 ends every readiness abort with.
const char kReadinessAdvice[] =
    "If the application's logic cannot guarantee this transfer's readiness, "
    "use a message send here.";

CounterSlice *g_slices = nullptr;
uint32_t g_linesPerChunk = 0;
uint32_t g_slotsPerChunk = 0;
uint32_t g_counterLimit = kMaxCountersPerPe;
std::atomic<CmiRegionQdFn> g_qdHook{nullptr};

// How data and signals reach another process; set at start-up, the same in
// every process.
bool g_useRma = false;       // one-sided gets, and regions registered
bool g_usePutSignal = false; // puts with signal
int g_putKinds[2] = {-1, -1}; // the backend's kinds, by SignalKind
size_t g_putMessageMax = 0;   // a put of at most this many bytes is a message
int g_signalAm = -1;          // the active message of CmiSignal
bool g_verbose = false;       // +region_verbose
double g_destroyReportS = 30; // +region_destroy_report_s
// The ways a transfer to another process goes, each said once per process
// under +region_verbose (showPath).
enum Path {
  kPathPutSignal,    // a put with signal
  kPathPutMessage,   // one message with the data and the signal
  kPathSignalMessage,
  kPathSignalShared, // a host peer's decrement through the shared area
  kPathPutArena,     // a host peer's copy into the region arena
  kPathGetArena,
  kPathPutXpmem,     // a host peer's copy through an xpmem attachment
  kPathGetXpmem,
  kPathPutDeviceIpc, // a host peer's device copy through an IPC mapping
  kPathGetDeviceIpc,
  kPathPutDeviceSignal, // a device put with signal through the network
  kPathGetDeviceRdma,   // a device get through the network
  kPathPutDeviceStaged, // a device put staged through host memory
  kPathGetDeviceStaged,
  kNumPaths
};
std::atomic<bool> g_pathShown[kNumPaths] = {};
// regions whose registration the network refused, and their notice
std::atomic<int> g_regionRefusals{0};
std::atomic<bool> g_regionRefusedWarned{false};
#if CMI_REGION_CHECKS
int g_completionDelayUs = 0;   // +region_test_completion_delay
int g_registrationDelayMs = 0; // +region_test_registration_delay
bool g_noticeFirst = false;    // +region_test_notice_first
int g_takeDelayMs = 0;         // +region_test_take_delay
// +region_test_refuse_device_reg: the backend refuses device memory, on
// every LCI device or on +region_test_refuse_lci_device's
int g_refuseLciDevice = -1;
bool refuseDeviceMemory(const void *p, size_t, int dev) {
  const CmiDeviceOps *ops = deviceOps();
  return (g_refuseLciDevice < 0 || dev == g_refuseLciDevice) &&
         ops != nullptr && ops->pointerDevice(p) >= 0;
}
// +region_test_refuse_region_reg: the backend refuses whatever is registered
// while g_refusingRegion is set, around CmiRegionCreate's registration
bool g_refuseRegions = false;
thread_local bool g_refusingRegion = false;
bool refuseRegionMemory(const void *, size_t, int) { return g_refusingRegion; }
#endif

// Flag bits and device numbers not defined yet are refused, so that they
// can be given a meaning later without changing what a program does.
void checkFlags(int flags, int known, const char *call) {
  if (flags & ~known)
    CmiAbort("%s: unknown flags 0x%x\n", call, (unsigned)(flags & ~known));
}

// The kind and device of a region's memory, checked through the device
// operations at both ends of [base, base + bytes) (design 8, P12: managed
// memory is refused for both kinds).
void checkMemory(const void *base, size_t bytes, CmiMemKind kind, int devId,
                 const char *call) {
  if (kind != CMI_MEM_HOST && kind != CMI_MEM_DEVICE)
    CmiAbort("%s: unknown memory kind %d\n", call, (int)kind);
  if (kind == CMI_MEM_HOST && devId != 0)
    CmiAbort("%s: device %d given for host memory; pass 0\n", call, devId);
  const CmiDeviceOps *ops =
      kind == CMI_MEM_DEVICE ? needDeviceOps(call) : deviceOps();
  if (ops == nullptr || base == nullptr || bytes == 0) return;
  const void *ends[2] = {base, (const char *)base + bytes - 1};
  for (const void *p : ends) {
    int dev = ops->pointerDevice(p);
    if (dev == CMI_DEVICE_MANAGED) {
      CmiAbort("%s: %p is managed (unified) memory, which regions refuse; "
               "use device or host memory\n", call, p);
    } else if (kind == CMI_MEM_HOST) {
      if (dev >= 0)
        CmiAbort("%s: %p is memory of device %d; pass CMI_MEM_DEVICE\n",
                 call, p, dev);
    } else if (dev < 0) {
      CmiAbort("%s: %p is not device memory; pass CMI_MEM_HOST\n", call, p);
    } else if (dev != devId) {
      CmiAbort("%s: %p is memory of device %d, not of device %d\n", call, p,
               dev, devId);
    }
  }
}

void checkOwner(int ownerPe, const char *call, const char *what) {
  if (ownerPe != CmiMyPe())
    CmiAbort("%s: the %s belongs to PE %d; call this on that PE, not on PE %d\n",
             call, what, ownerPe, CmiMyPe());
}

} // namespace

CpvStaticDeclare(PeState *, regionPeState);
CpvStaticDeclare(int, regionFireHandlerIdx);
CpvStaticDeclare(int, regionDoneHandlerIdx);
CpvStaticDeclare(int, regionPutDataHandlerIdx);
CpvStaticDeclare(int, regionGetRequestHandlerIdx);
CpvStaticDeclare(int, regionGetReplyHandlerIdx);
CpvStaticDeclare(int, regionSignalMsgHandlerIdx);

namespace cmi_region {

PeState *peState() { return CpvAccess(regionPeState); }

CounterLine *lineOf(int rank, uint32_t index) {
  if (rank < 0 || rank >= CmiMyNodeSize() || index >= kMaxCountersPerPe)
    return nullptr;
  CounterLine *chunk = g_slices[rank]
                           .chunks[index / g_linesPerChunk]
                           .load(std::memory_order_acquire);
  return chunk ? chunk + index % g_linesPerChunk : nullptr;
}

RegionSlot *regionSlotOf(int rank, uint32_t slot) {
  if (rank < 0 || rank >= CmiMyNodeSize() || slot >= kMaxRegionsPerPe)
    return nullptr;
  RegionSlot *chunk = g_slices[rank]
                          .slotChunks[slot / g_slotsPerChunk]
                          .load(std::memory_order_acquire);
  return chunk ? chunk + slot % g_slotsPerChunk : nullptr;
}

void qdCount(int created, int processed) {
  CmiRegionQdFn fn = g_qdHook.load(std::memory_order_acquire);
  if (fn != nullptr) fn(created, processed);
}

#if CMI_REGION_CHECKS
void testCompletionDelay() {
  if (g_completionDelayUs <= 0) return;
  double end = CmiWallTimer() + g_completionDelayUs * 1e-6;
  while (CmiWallTimer() < end) {
  }
}

int testRegistrationDelayMs() { return g_registrationDelayMs; }
bool testNoticeFirst() { return g_noticeFirst; }
#endif

// The handler index is the same on every PE, so any PE of the process may
// queue the message for another.
void postDoneOn(int rank, CmiDoneFn fn, void *arg) {
  if (fn == nullptr) return;
  auto *m = static_cast<DoneMsg *>(CmiAlloc(sizeof(DoneMsg)));
  m->fn = fn;
  m->arg = arg;
  CmiSetHandler(m, CpvAccess(regionDoneHandlerIdx));
  reinterpret_cast<CmiMessageHeader *>(m)->messageSize = sizeof(DoneMsg);
  CmiPushPE(rank, m);
}

void postDone(CmiDoneFn fn, void *arg) { postDoneOn(CmiMyRank(), fn, arg); }

} // namespace cmi_region

namespace {

// The line of a new counter: chunks are allocated on first use by the owner
// PE, the only writer of its chunk table, and published with a release store
// for the threads that look a line up. A line's owner rank and index are set
// here, before the chunk is published, and never change.
CounterLine *allocLine(PeState *ps, uint32_t index) {
  std::atomic<CounterLine *> &slot =
      g_slices[ps->rank].chunks[index / g_linesPerChunk];
  CounterLine *chunk = slot.load(std::memory_order_relaxed);
  if (chunk == nullptr) {
    // a page of the shared counter area where the process has one (design
    // 5.1), at a place fixed by (rank, index), so that host peers find it;
    // private memory without the area or if the page could not be reserved,
    // and targets of its lines then do not get kTargetCountShared
    chunk = areaLines(ps->rank, index / g_linesPerChunk);
    if (chunk == nullptr) {
      size_t page = std::max<size_t>(CmiGetPageSize(), CMI_CACHE_LINE_SIZE);
      chunk = static_cast<CounterLine *>(alignedAlloc(
          page, g_linesPerChunk * sizeof(CounterLine), "CmiCounterCreate"));
    }
    uint32_t first = index / g_linesPerChunk * g_linesPerChunk;
    for (uint32_t i = 0; i < g_linesPerChunk; i++) {
      new (&chunk[i]) CounterLine();
      chunk[i].ownerRank = ps->rank;
      chunk[i].index = first + i;
    }
    slot.store(chunk, std::memory_order_release);
  }
  return chunk + index % g_linesPerChunk;
}

// A region slot, allocated as allocLine allocates lines.
RegionSlot *allocSlot(PeState *ps, uint32_t slot) {
  std::atomic<RegionSlot *> &entry =
      g_slices[ps->rank].slotChunks[slot / g_slotsPerChunk];
  RegionSlot *chunk = entry.load(std::memory_order_relaxed);
  if (chunk == nullptr) {
    // in the shared counter area too, for host peers: their puts without a
    // counter count there, and they check the generation
    chunk = areaSlots(ps->rank, slot / g_slotsPerChunk);
    if (chunk == nullptr) chunk = new RegionSlot[g_slotsPerChunk];
    for (uint32_t i = 0; i < g_slotsPerChunk; i++) {
      chunk[i].landed.store(0, std::memory_order_relaxed);
      chunk[i].generation.store(0, std::memory_order_relaxed);
      chunk[i].flush.store(0, std::memory_order_relaxed);
    }
    entry.store(chunk, std::memory_order_release);
  }
  return chunk + slot % g_slotsPerChunk;
}

// A line of this process's table names its owner PE by rank; a host peer's
// line is named by the target's PE.
constexpr int kOwnerHere = -1;

#if CMI_REGION_CHECKS
[[noreturn]] void abortReadiness(const char *call, const CounterLine *L,
                                 int ownerPe, const char *fmt, ...) {
  char what[512];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(what, sizeof(what), fmt, ap);
  va_end(ap);
  if (ownerPe == kOwnerHere) ownerPe = CmiNodeFirst(CmiMyNode()) + L->ownerRank;
  CmiAbort("%s: counter %u (generation %u) of PE %d, round %u: %s. %s\n", call,
           L->index, L->generation.load(std::memory_order_relaxed), ownerPe,
           L->armedRounds.load(std::memory_order_relaxed), what,
           kReadinessAdvice);
}
#endif

// The decrement of a contribution of weight k (design 4.2, 5.4), the same
// whether the line is in this process or in a host peer's area: an atomic
// read-modify-write on one word, address-free (5.2). Returns whether it
// completed the round. The count check is for a target's counter; a local
// counter's completion that comes before its re-arm is no readiness error,
// and counts toward the next round.
inline bool decrement(CounterLine *L, int32_t k, const char *call,
                      bool checked, int ownerPe) {
  int32_t old = L->word.fetch_sub(k, std::memory_order_acq_rel);
#if CMI_REGION_CHECKS
  if (checked && old < k)
    abortReadiness(call, L, ownerPe,
                   "a contribution arrived after the round fired and before "
                   "the owner re-armed it (count %d, contribution %d)",
                   old, k);
#else
  (void)call;
  (void)checked;
  (void)ownerPe;
#endif
  // the word went from above zero to zero or below: this contribution
  // completed the round (with k > 1 it may also start the next)
  return old > 0 && old <= k;
}

// A contribution within the owner's process (design 5.3 (a), (c)): the one
// that takes the word to zero queues the counter's message on the owner PE.
// The message is read before the decrement, so a destroy that completes
// right after the decrement cannot hand this thread another counter's
// message.
inline void contribute(CounterLine *L, int32_t k, const char *call,
                       bool checked = true) {
  void *fire = L->fireMsg.load(std::memory_order_relaxed);
  if (decrement(L, k, call, checked, kOwnerHere) && fire != nullptr)
    CmiPushPE(L->ownerRank, fire);
}

// A host peer's contribution, through its mapping of the owner's area
// (design 5.2 (b)). The one that takes the word to zero pushes the line onto
// the owner PE's fired list, which the owner PE takes whole from its
// scheduler and queues the counter's message for each line on it
// (CmiRegionTakeFired). The push releases and the take acquires, so the
// owner sees every contribution of the round (5.4). The action flag is read
// before the decrement, for the reason contribute reads the message first.
// A line is on the list at most once: it fires again only after a re-arm,
// which is legal only once the round's handler has started, after the take.
// k is the contribution's weight (a batch of device copies, design 5.3 (b)).
inline void contributePeer(CounterLine *L, std::atomic<uint32_t> *fired,
                           const CmiTarget &t, const char *call,
                           int32_t k = 1) {
  bool action = (L->flags.load(std::memory_order_relaxed) & kLineHasAction) != 0;
  if (!decrement(L, k, call, true, t.ownerPe) || !action) return;
  uint32_t prev = fired->load(std::memory_order_relaxed);
  do {
    L->firedNext.store(prev, std::memory_order_relaxed);
  } while (!fired->compare_exchange_weak(prev, t.counterIndex + 1,
                                         std::memory_order_release,
                                         std::memory_order_relaxed));
}

// A local (source-completion) counter's contribution.
inline void contributeLocal(CmiCounter local, const char *call) {
  contribute(local->line, 1, call, false);
}

} // namespace

void cmi_region::contributeHere(CounterLine *L, int32_t k, const char *call,
                                bool checked) {
  contribute(L, k, call, checked);
}

void cmi_region::contributePeerK(CounterLine *L, int32_t k,
                                 std::atomic<uint32_t> *fired,
                                 const CmiTarget &t, const char *call) {
  contributePeer(L, fired, t, call, k);
}

namespace {

void rearmInternal(CmiCounterRec *c, int32_t n) {
  CounterLine *L = c->line;
  c->roundsArmed++;
  c->curN = n;
  c->sumArmed += (uint64_t)n;
  L->armedRounds.store(c->roundsArmed, std::memory_order_release);
  int32_t v = L->word.fetch_add(n, std::memory_order_acq_rel) + n;
  // the next round had already arrived in full (design 4.2); below zero,
  // more than that, and the action re-arms again to count the rest
  void *fire = L->fireMsg.load(std::memory_order_relaxed);
  if (v <= 0 && fire != nullptr) CmiPushPE(L->ownerRank, fire);
}

void runAction(CmiCounterRec *c, const CmiCounterAction &a, uint32_t round) {
  if (a.kind == CMI_ACTION_FN) {
    a.fn(a.arg, c);
  } else if (a.kind == CMI_ACTION_HANDLER) {
    auto *m = static_cast<CmiCounterFiredMsg *>(
        CmiAlloc(sizeof(CmiCounterFiredMsg)));
    m->counter = c;
    m->round = round;
    CmiSetHandler(m, a.handler);
    reinterpret_cast<CmiMessageHeader *>(m)->messageSize =
        sizeof(CmiCounterFiredMsg);
    CmiHandleMessage(m);
  }
}

// The GPUDirect flush, on the owner PE: once per device whose network
// writes into this counter's device regions arrived since the last flush.
// The round's decrements ordered the bits before this exchange; a host
// counter's firing costs one relaxed load.
void flushPending(CounterLine *L) {
  if (L->devPending.load(std::memory_order_relaxed) == 0) return;
  uint32_t p = L->devPending.exchange(0, std::memory_order_acquire);
  if (p == 0) return;
  const CmiDeviceOps *ops = deviceOps();
  if (ops == nullptr || ops->flushRemoteWrites == nullptr) return;
  if (p & devBit(-1)) {
    int n = ops->numDevices != nullptr ? ops->numDevices() : 32;
    for (int d = 0; d < n; d++) ops->flushRemoteWrites(d);
    return;
  }
  for (int d = 0; d < 31; d++)
    if (p & (1u << d)) ops->flushRemoteWrites(d);
}

// The counter's message: runs its action on the owner PE (design 5.3). A
// message whose counter was destroyed while it waited gives its index back;
// one whose counter's destroy was called but has not completed consumes the
// round and runs no action, so that the action never runs once
// CmiCounterDestroy has been called, whichever finishes first.
void fireHandler(void *vmsg) {
  auto *m = static_cast<FireMsg *>(vmsg);
  PeState *ps = peState();
  CmiCounterRec *c =
      m->index < ps->counters.size() ? ps->counters[m->index] : nullptr;
  if (c == nullptr || c->generation != m->generation) {
    if (m->index < ps->withheld.size() && ps->withheld[m->index]) {
      ps->withheld[m->index] = 0;
      ps->freeCounters.push_back(m->index);
    }
    return;
  }
  c->roundsStarted++;
  c->sumStarted += (uint64_t)c->curN;
  qdCount(0, c->curN);
  if (c->state != ObjState::Live) return;
  flushPending(c->line);
  uint32_t round = c->roundsStarted;
  CmiCounterAction a = c->action;
  // may queue m again, so m is not touched after this
  if (c->flags & CMI_COUNTER_AUTO_REARM) rearmInternal(c, c->curN);
  runAction(c, a, round);
}

void doneHandler(void *vmsg) {
  auto *m = static_cast<DoneMsg *>(vmsg);
  CmiDoneFn fn = m->fn;
  void *arg = m->arg;
  CmiFree(m);
  fn(arg);
}

// A round of the counter has fired and its action has not started: its
// message is queued, or about to be (design 4.2). With no action, never.
bool actionPending(const CmiCounterRec *c) {
  return c->action.kind != CMI_ACTION_NONE &&
         c->line->word.load(std::memory_order_acquire) <= 0 &&
         c->roundsStarted < c->roundsArmed;
}

// Ends the counter: by its destroy (reportQd), or by CmiCounterMove, which
// leaves the contributions it carries created and not processed, for the
// counter CmiCounterCreateFrom makes to process.
void completeCounter(CmiCounterRec *c, bool reportQd = true) {
  PeState *ps = peState();
  CounterLine *L = c->line;
  int32_t word = L->word.load(std::memory_order_acquire);
  bool hasAction = c->action.kind != CMI_ACTION_NONE;
  if (hasAction && reportQd) {
    // contributions counted as created whose rounds QD has not seen consumed
    // (design 4.8): a partly filled round, or a fired one whose action had
    // not started
    int64_t landed = (int64_t)c->sumArmed - word;
    int64_t unconsumed = landed - (int64_t)c->sumStarted;
    if (unconsumed > 0) qdCount(0, (int)unconsumed);
  }
  // Fired and queued (or about to be): the index waits for the message's
  // handler, so that no later counter there queues it a second time.
  // This covers a host peer's firing from its decrement on: before its push
  // onto the fired list (contributePeer), while the index is on the list,
  // and once this PE has taken it and queued the message
  // (CmiRegionTakeFired). After that decrement the word stays at or below 0,
  // and roundsStarted stays below roundsArmed, until the message's handler
  // starts: a re-arm is legal only from then on, and the handler runs only
  // once this PE has taken the index from the list. So queued holds
  // throughout, the handler, finding the counter gone, gives the index back,
  // and a new counter takes it only after the push has been taken and
  // handled; no reused index is ever on a fired list.
  bool queued = actionPending(c);
  L->flags.store(0, std::memory_order_release);
  L->fireMsg.store(nullptr, std::memory_order_relaxed);
  L->word.store(0, std::memory_order_relaxed);
  L->generation.fetch_add(1, std::memory_order_release);
  ps->counters[c->index] = nullptr;
  if (queued) {
    if (ps->withheld.size() <= c->index) ps->withheld.resize(c->index + 1, 0);
    ps->withheld[c->index] = 1;
  } else {
    ps->freeCounters.push_back(c->index);
  }
  postDone(c->done, c->doneArg);
  delete c;
}

// The contributions that have reached the counter's word (design 10.2),
// since it was created (by CmiCounterCreateFrom: since then).
int64_t landedOf(const CmiCounterRec *c) {
  return (int64_t)c->sumArmed -
         c->line->word.load(std::memory_order_acquire) - c->landedBase;
}

void scheduleRecheck(ObjKind kind, uint32_t slot, uint32_t gen, bool &flag);

// A destroy completes once every attached process has sent its notice and
// every contribution the notices report has landed (expected also counts the
// owner's own, from CmiCounterContribute); a counter's also waits for the
// regions it was paired with.
void tryCompleteCounter(CmiCounterRec *c) {
  if (c->state != ObjState::Destroying || !c->balance.empty() ||
      !c->pairedRegions.empty())
    return;
  if (landedOf(c) < (int64_t)c->expected) {
    scheduleRecheck(ObjKind::Counter, c->index, c->generation, c->recheck);
    return;
  }
  completeCounter(c);
}

void completeRegion(CmiRegionRec *r) {
  PeState *ps = peState();
  // network writes into a device region are visible to device work issued
  // after its done callback (puts without a counter, rounds never fired)
  if (r->kind == CMI_MEM_DEVICE && r->mr != comm_backend::MR_NULL) {
    const CmiDeviceOps *ops = deviceOps();
    if (ops != nullptr && ops->flushRemoteWrites != nullptr)
      ops->flushRemoteWrites(r->devId);
  }
  ps->regionGen[r->slot]++;
  // before the memory goes: an in-process put through a target of this
  // region now aborts
  regionSlotOf(ps->rank, r->slot)
      ->generation.store(ps->regionGen[r->slot], std::memory_order_release);
  ps->regions[r->slot] = nullptr;
  ps->freeRegions.push_back(r->slot);
  if (r->mr != comm_backend::MR_NULL) comm_backend::deregisterMemory(r->mr);
  if (r->runtimeAllocated) {
    if (r->kind == CMI_MEM_DEVICE) deviceOps()->freeDevice(r->base);
    else if (r->inArena) arenaFree(r->base, r->bytes);
    else alignedFree(r->base);
  }
  postDone(r->done, r->doneArg);
  // a counter's destroy waits for the regions it was paired with
  std::vector<CmiCounterRec *> paired;
  paired.swap(r->pairedCounters);
  for (CmiCounterRec *c : paired) {
    auto &v = c->pairedRegions;
    v.erase(std::remove(v.begin(), v.end(), r), v.end());
  }
  delete r;
  for (CmiCounterRec *c : paired) tryCompleteCounter(c);
}

// The region's puts have landed (design 10.2): those without a counter by
// the region's own count, those with one by their counters'.
void tryCompleteRegion(CmiRegionRec *r) {
  if (r->state != ObjState::Destroying || !r->balance.empty()) return;
  RegionSlot *rs = regionSlotOf(peState()->rank, r->slot);
  bool waiting = rs->landed.load(std::memory_order_acquire) < r->expectedUncounted;
  for (CmiCounterRec *c : r->pairedCounters) {
    // Exact for a counter paired with this region alone. For a counter
    // shared with another region in use or a target with no region, others'
    // contributions can make up for a put of this region still in flight;
    // correctness rests on the rule in CmiRegionDestroy's documentation.
    if (landedOf(c) < (int64_t)c->expected) waiting = true;
  }
  if (waiting) {
    scheduleRecheck(ObjKind::Region, r->slot, r->generation, r->recheck);
    return;
  }
  completeRegion(r);
}

// A destroy waiting for contributions in flight looks again shortly; they
// land at poll time, on threads that do not know about the destroy.
struct Recheck {
  ObjKind kind;
  uint32_t slot, gen;
};

void recheckFn(void *arg, double) {
  Recheck *rc = static_cast<Recheck *>(arg);
  PeState *ps = peState();
  if (rc->kind == ObjKind::Region) {
    if (rc->slot < ps->regions.size() && ps->regions[rc->slot] != nullptr &&
        ps->regions[rc->slot]->generation == rc->gen) {
      ps->regions[rc->slot]->recheck = false;
      tryCompleteRegion(ps->regions[rc->slot]);
    }
  } else if (rc->slot < ps->counters.size() && ps->counters[rc->slot] &&
             ps->counters[rc->slot]->generation == rc->gen) {
    ps->counters[rc->slot]->recheck = false;
    tryCompleteCounter(ps->counters[rc->slot]);
  }
  delete rc;
}

void scheduleRecheck(ObjKind kind, uint32_t slot, uint32_t gen, bool &flag) {
  if (flag) return;
  flag = true;
  CcdCallFnAfter(recheckFn, new Recheck{kind, slot, gen}, 0.05);
}

// The processes a destroy still waits for, for its report: how many, and
// the first one's number and balance (registrations minus notices).
void describeBalance(const std::unordered_map<int, int> &balance, char *out,
                     size_t n) {
  int first = -1, b = 0;
  for (const auto &kv : balance)
    if (first < 0 || kv.first < first) {
      first = kv.first;
      b = kv.second;
    }
  snprintf(out, n,
           "%zu processes have not detached (process %d first, %s); each "
           "must call CmiDetachTarget, or destroy with CMI_DESTROY_DETACH_ALL",
           balance.size(), first,
           b > 0 ? "registered, no notice yet"
                 : "its notice arrived before its registration");
}

// A destroy still waiting after +region_destroy_report_s seconds says once,
// on stderr and in every build, what it waits for: a process that never
// detaches, or a contribution that never lands (a lost one, or a counter
// shared against the rule of CmiRegionDestroy's documentation).
void reportFn(void *arg, double) {
  Recheck *rc = static_cast<Recheck *>(arg);
  PeState *ps = peState();
  char what[512];
  what[0] = 0;
  if (rc->kind == ObjKind::Region) {
    CmiRegionRec *r = rc->slot < ps->regions.size() ? ps->regions[rc->slot]
                                                    : nullptr;
    if (r != nullptr && r->generation == rc->gen &&
        r->state == ObjState::Destroying) {
      RegionSlot *rs = regionSlotOf(ps->rank, r->slot);
      uint64_t landed = rs->landed.load(std::memory_order_acquire);
      if (!r->balance.empty()) {
        describeBalance(r->balance, what, sizeof(what));
      } else if (landed < r->expectedUncounted) {
        snprintf(what, sizeof(what),
                 "%llu of the %llu puts without a counter that the notices "
                 "report have landed", (unsigned long long)landed,
                 (unsigned long long)r->expectedUncounted);
      } else {
        for (CmiCounterRec *c : r->pairedCounters)
          if (landedOf(c) < (int64_t)c->expected) {
            snprintf(what, sizeof(what),
                     "counter %u has %lld of the %llu contributions its "
                     "notices report and CmiCounterContribute made", c->index,
                     (long long)landedOf(c), (unsigned long long)c->expected);
            break;
          }
      }
      CmiError("Reconverse> regions: CmiRegionDestroy of region slot %u "
               "(generation %u) of PE %d has waited %g s: %s\n", r->slot,
               r->generation, r->ownerPe, g_destroyReportS,
               what[0] ? what : "nothing it can name");
    }
  } else {
    CmiCounterRec *c = rc->slot < ps->counters.size() ? ps->counters[rc->slot]
                                                      : nullptr;
    if (c != nullptr && c->generation == rc->gen &&
        c->state == ObjState::Destroying) {
      if (!c->balance.empty())
        describeBalance(c->balance, what, sizeof(what));
      else if (!c->pairedRegions.empty())
        snprintf(what, sizeof(what),
                 "%zu regions it was paired with in CmiTargetMake are not "
                 "destroyed yet (region slot %u first)",
                 c->pairedRegions.size(), c->pairedRegions[0]->slot);
      else if (landedOf(c) < (int64_t)c->expected)
        snprintf(what, sizeof(what),
                 "%lld of the %llu contributions its notices report and "
                 "CmiCounterContribute made have landed",
                 (long long)landedOf(c), (unsigned long long)c->expected);
      CmiError("Reconverse> regions: CmiCounterDestroy of counter %u "
               "(generation %u) of PE %d has waited %g s: %s\n", c->index,
               c->generation, c->ownerPe, g_destroyReportS,
               what[0] ? what : "nothing it can name");
    }
  }
  delete rc;
}

void scheduleReport(ObjKind kind, uint32_t slot, uint32_t gen) {
  if (g_destroyReportS <= 0) return;
  CcdCallFnAfter(reportFn, new Recheck{kind, slot, gen},
                 g_destroyReportS * 1000.0);
}

AttachEntry entryOf(const CmiRegionRec *r) {
  AttachEntry e{};
  e.ownerPe = r->ownerPe;
  e.slot = r->slot;
  e.gen = r->generation;
  e.kind = (uint8_t)ObjKind::Region;
  return e;
}

AttachEntry entryOf(const CmiCounterRec *c) {
  AttachEntry e{};
  e.ownerPe = c->ownerPe;
  e.slot = c->index;
  e.gen = c->generation;
  e.kind = (uint8_t)ObjKind::Counter;
  return e;
}

void requestDetachAll(const std::unordered_map<int, int> &balance,
                      const AttachEntry &e) {
  for (const auto &b : balance)
    if (b.second > 0) sendDetachRequest(b.first, e);
}

} // namespace

// ---------------------------------------------------------------------------
// The owner's side of the attach protocol (design 10.1)

namespace cmi_region {

bool applyAttach(AttachOp op, const AttachEntry &e, const CountEntry *counts,
                 int fromNode) {
  PeState *ps = peState();
  CmiRegionRec *r = nullptr;
  CmiCounterRec *c = nullptr;
  if (e.kind == (uint8_t)ObjKind::Region) {
    if (e.slot < ps->regions.size() && ps->regions[e.slot] != nullptr &&
        ps->regions[e.slot]->generation == e.gen)
      r = ps->regions[e.slot];
  } else if (e.slot < ps->counters.size() && ps->counters[e.slot] != nullptr &&
             ps->counters[e.slot]->generation == e.gen) {
    c = ps->counters[e.slot];
  }
  if (r == nullptr && c == nullptr) {
    // destroyed: a late registration is told to detach; a late notice is
    // dropped, and answered if detach callbacks wait for it
    if (op == AttachOp::Register) sendDetachRequest(fromNode, e);
    else if (e.replyToken != 0) sendDetachReply(fromNode, e.replyToken);
    return false;
  }
  // what the process contributed through this registration (10.2)
  std::vector<std::pair<uint32_t, uint32_t>> counted;
  if (op == AttachOp::Notice) {
    for (uint32_t i = 0; i < e.nCounts; i++) {
      const CountEntry &ce = counts[i];
      if (ce.counterIndex == kUncounted) {
        if (r) r->expectedUncounted += ce.count;
      } else if (ce.counterIndex < ps->counters.size() &&
                 ps->counters[ce.counterIndex] != nullptr &&
                 ps->counters[ce.counterIndex]->generation == ce.counterGen) {
        ps->counters[ce.counterIndex]->expected += ce.count;
        counted.push_back({ce.counterIndex, ce.counterGen});
      }
    }
  }
  std::unordered_map<int, int> &balance = r ? r->balance : c->balance;
  int b = balance[fromNode] += (op == AttachOp::Register ? 1 : -1);
  if (b == 0) balance.erase(fromNode);
  ObjState state = r ? r->state : c->state;
  int dflags = r ? r->destroyFlags : c->destroyFlags;
  if (op == AttachOp::Register && b > 0 && state == ObjState::Destroying &&
      (dflags & CMI_DESTROY_DETACH_ALL))
    sendDetachRequest(fromNode, e);
  if (r) tryCompleteRegion(r);
  else tryCompleteCounter(c);
  // a counter whose expected count rose may complete now; looked up again,
  // since the completions above can have freed it
  for (const auto &ig : counted)
    if (ig.first < ps->counters.size() && ps->counters[ig.first] != nullptr &&
        ps->counters[ig.first]->generation == ig.second)
      tryCompleteCounter(ps->counters[ig.first]);
  // Applied, a notice that arrived before its registration (balance -1)
  // included: a destroy called from now on waits until every balance is 0
  // and for the contributions the notice reported. The origin's detach
  // callbacks may run.
  if (op == AttachOp::Notice && e.replyToken != 0)
    sendDetachReply(fromNode, e.replyToken);
  return true;
}

} // namespace cmi_region

// ---------------------------------------------------------------------------
// Arrivals from another process (design 5.2 (c), 5.3): only the decrement,
// and the push of the counter's message, run where the network is polled.

namespace {

// The counter of a contribution that arrived from another process, which the
// network or a message names by index; generation is checked when known.
CounterLine *arrivedLine(int rank, uint32_t index, const uint32_t *gen,
                         const char *call) {
  CounterLine *L = lineOf(rank, index);
  if (L == nullptr ||
      !(L->flags.load(std::memory_order_acquire) & kLineLive) ||
      (gen != nullptr && L->generation.load(std::memory_order_relaxed) != *gen))
    CmiAbort("%s: a contribution from another process reached counter %u "
             "(generation %u) of PE %d, which was destroyed; the target is "
             "stale. %s\n", call, index, gen ? *gen : 0u,
             CmiNodeFirst(CmiMyNode()) + rank, kReadinessAdvice);
  return L;
}

// A contribution from another process has landed. QD counted it as created
// at issue (design 4.8); a counter with an action processes it with its
// round, and one with no action has no round, so it is processed here.
void contributeArrived(CounterLine *L, const char *call) {
  bool hasAction = L->fireMsg.load(std::memory_order_relaxed) != nullptr;
  contribute(L, 1, call);
  if (!hasAction) qdCount(0, 1);
}

// Put with signal, kind kSignalCounter: the data is in place. A counter
// named with device regions records their devices for the flush first.
void counterSignalHandler(void *, int destRank, uint16_t signal, int, size_t) {
  CounterLine *L = arrivedLine(destRank, signal, nullptr, "CmiPut");
  uint32_t m = L->devMask.load(std::memory_order_relaxed);
  if (m != 0) L->devPending.fetch_or(m, std::memory_order_release);
  contributeArrived(L, "CmiPut");
}

// Put with signal, kind kSignalRegion: a put without a counter landed. Into a
// device region, the flag for the owner's flush is set before the count is
// raised, so that a reader of the count sees the flag
// (CmiRegionLandedUncounted).
void regionSignalHandler(void *, int destRank, uint16_t signal, int, size_t) {
  RegionSlot *rs = regionSlotOf(destRank, signal);
  if (rs == nullptr)
    CmiAbort("CmiPut: a put from another process reached region slot %u of "
             "PE %d, which never existed\n", signal,
             CmiNodeFirst(CmiMyNode()) + destRank);
  if (rs->flush.load(std::memory_order_relaxed) & kSlotDevice)
    rs->flush.fetch_or(kSlotFlushPending, std::memory_order_release);
  rs->landed.fetch_add(1, std::memory_order_release);
  qdCount(0, 1);
}

// CmiSignal from another process: an active message, handled at poll time.
struct SignalMsg {
  char core[CmiMsgHeaderSizeBytes];
  int32_t rank;
  uint32_t index, gen;
};

void signalAmHandler(comm_backend::Status status) {
#if CMK_SHRINK_EXPAND
  CmiRescaleCountAmArrived();
#endif
  auto *m = static_cast<SignalMsg *>(const_cast<void *>(status.local_buf));
  contributeArrived(arrivedLine(m->rank, m->index, &m->gen, "CmiSignal"),
                    "CmiSignal");
  CmiFree(m);
}

// The same as a Converse message to the owner PE, where the backend takes
// only one active-message handler (LCW): handled from the owner's scheduler.
void signalMsgHandler(void *vmsg) {
  auto *m = static_cast<SignalMsg *>(vmsg);
  contributeArrived(arrivedLine(m->rank, m->index, &m->gen, "CmiSignal"),
                    "CmiSignal");
  CmiFree(m);
}

// A put carried in a message, where the network has no put with signal, or
// for a small put where it is emulated. Handled on the owner PE: the copy
// runs there, not where the network is polled (W7).
struct PutDataMsg {
  char core[CmiMsgHeaderSizeBytes];
  uint64_t pieceAddr, offset, bytes;
  uint32_t regionSlot, regionGen, counterIndex, counterGen;
  uint16_t flags;
  uint16_t pad;
  int32_t fromPe;
  // the data follows
};

CmiRegionRec *liveRegion(uint32_t slot, uint32_t gen, int fromPe,
                         const char *call) {
  PeState *ps = peState();
  if (slot >= ps->regions.size() || ps->regions[slot] == nullptr ||
      ps->regions[slot]->generation != gen)
    CmiAbort("%s: a transfer from PE %d reached region slot %u (generation "
             "%u) of PE %d, which was destroyed. %s\n", call, fromPe, slot,
             gen, CmiMyPe(), kReadinessAdvice);
  return ps->regions[slot];
}

// The bytes a message names lie inside the region: a corrupt target aborts
// rather than write or read outside it.
void checkInRegion(const CmiRegionRec *r, uint64_t addr, uint64_t bytes,
                   int fromPe, const char *call) {
  uint64_t base = (uint64_t)(uintptr_t)r->base;
  if (addr < base || addr - base > r->bytes || bytes > r->bytes - (addr - base))
    CmiAbort("%s: a transfer from PE %d of %llu bytes at 0x%llx falls outside "
             "region slot %u of PE %d (%zu bytes at 0x%llx); the target is "
             "corrupt\n", call, fromPe, (unsigned long long)bytes,
             (unsigned long long)addr, r->slot, CmiMyPe(), r->bytes,
             (unsigned long long)base);
}

// A put that a message carried is in place: its counter, or its region's
// landed count.
void putLanded(uint16_t flags, uint32_t counterIndex, uint32_t counterGen,
               uint32_t regionSlot) {
  if (flags & kTargetHasCounter) {
    contributeArrived(arrivedLine(peState()->rank, counterIndex, &counterGen,
                                  "CmiPut"),
                      "CmiPut");
  } else {
    regionSlotOf(peState()->rank, regionSlot)
        ->landed.fetch_add(1, std::memory_order_release);
    qdCount(0, 1);
  }
}

// The owner's copy of a staged put into its device region (kStagedArrival)
// or out of it for a staged get (kStagedReply): the pinned buffer, and what
// its completion lands or replies to.
struct StagedOwner {
  void *bounce;
  uint64_t bytes;
  uint32_t counterIndex, counterGen, regionSlot, regionGen;
  uint16_t flags;
  int32_t pe;  // the origin, or the reader
  void *reply; // the reader's GetCtx
};

// Issues the owner's copy on the runtime stream of the region's device, as
// a batch entry of kind kind (deviceEntryDone).
void ownerStagedCopy(const CmiRegionRec *r, void *dst, const void *src,
                     StagedOwner *s, uint8_t kind) {
  DeviceCopy c{};
  c.put = kind == kStagedArrival;
  c.kind = kind;
  c.net = s;
  deviceIssue(dst, src, s->bytes, deviceOps()->runtimeStream(r->devId), c);
}

// A put into a device region lands at the owner's copy's completion; one of
// 0 bytes (a device put through the network sends those) has nothing to
// copy and lands here.
void putDataHandler(void *vmsg) {
  auto *m = static_cast<PutDataMsg *>(vmsg);
  CmiRegionRec *r = liveRegion(m->regionSlot, m->regionGen, m->fromPe, "CmiPut");
  checkInRegion(r, m->pieceAddr + m->offset, m->bytes, m->fromPe, "CmiPut");
  char *dst = (char *)(uintptr_t)m->pieceAddr + m->offset;
  if (r->kind == CMI_MEM_DEVICE && m->bytes > 0) {
    auto *s = new StagedOwner{stagingAcquire(m->bytes, "CmiPut"), m->bytes,
                              m->counterIndex, m->counterGen, m->regionSlot,
                              m->regionGen, m->flags, m->fromPe, nullptr};
    memcpy(s->bounce, m + 1, m->bytes);
    CmiFree(m);
    ownerStagedCopy(r, dst, s->bounce, s, kStagedArrival);
    return;
  }
  memcpy(dst, m + 1, m->bytes);
  putLanded(m->flags, m->counterIndex, m->counterGen, m->regionSlot);
  CmiFree(m);
}

// A get without one-sided support: a request to the owner PE, which answers
// with the bytes.
struct GetCtx {
  CmiAttachRec *rec;
  CmiCounter local;
  void *dst;
  CmiAttachmentRec *handle; // its in-flight count
  // a device get through the network (deviceEntryDone): its
  // destination's registration, or null; and what the batch issues
  SourceReg *reg;
  comm_backend::mr_t mr;
  uint64_t src;
  size_t bytes;
  uint32_t flushBits; // devBit of a device dst, for local's flush; or 0
  // a staged get into device memory: dst's device, and the pinned buffer
  // the reply is copied through
  bool stageDst;
  int dstDev;
  void *bounce;
};
struct GetRequestMsg {
  char core[CmiMsgHeaderSizeBytes];
  uint64_t src, bytes;
  uint32_t regionSlot, regionGen;
  int32_t replyPe;
  GetCtx *ctx;
};
struct GetReplyMsg {
  char core[CmiMsgHeaderSizeBytes];
  uint64_t bytes;
  GetCtx *ctx;
  // the data follows
};

// The reader checked that the reply fits a message (CmiGet).
void sendGetReply(int replyPe, GetCtx *ctx, const void *data, uint64_t bytes) {
  int size = (int)(sizeof(GetReplyMsg) + bytes);
  auto *r = static_cast<GetReplyMsg *>(CmiAlloc(size));
  r->bytes = bytes;
  r->ctx = ctx;
  memcpy(r + 1, data, bytes);
  CmiSetHandler(r, CpvAccess(regionGetReplyHandlerIdx));
  CmiSyncSendAndFree(replyPe, size, r);
}

// From a device region (a staged get), the reply waits for the owner's copy
// out of it.
void getRequestHandler(void *vmsg) {
  auto *m = static_cast<GetRequestMsg *>(vmsg);
  CmiRegionRec *reg = liveRegion(m->regionSlot, m->regionGen, m->replyPe,
                                 "CmiGet");
  checkInRegion(reg, m->src, m->bytes, m->replyPe, "CmiGet");
  const void *src = (const void *)(uintptr_t)m->src;
  if (reg->kind == CMI_MEM_DEVICE) {
    auto *s = new StagedOwner{stagingAcquire(m->bytes, "CmiGet"), m->bytes, 0,
                              0, 0, 0, 0, m->replyPe, m->ctx};
    CmiFree(m);
    ownerStagedCopy(reg, s->bounce, src, s, kStagedReply);
    return;
  }
  sendGetReply(m->replyPe, m->ctx, src, m->bytes);
  CmiFree(m);
}

// A get has completed at the reader: by the network, or by the reply. The
// handle's count goes down after the local counter's decrement, so a PE
// that reads it 0 sees that decrement too. The handle is never freed.
void getDone(GetCtx *ctx) {
  sourceRelease(ctx->reg);
  // the network wrote dst: local's firing flushes its device
  if (ctx->flushBits != 0 && ctx->local != nullptr)
    ctx->local->line->devPending.fetch_or(ctx->flushBits,
                                          std::memory_order_release);
  if (ctx->local != nullptr) contributeLocal(ctx->local, "CmiGet");
  qdCount(0, 1);
  ctx->handle->inFlight.fetch_sub(1, std::memory_order_release);
  operationDone(ctx->rec);
  delete ctx;
}

// Into device memory (a staged get), through a pinned buffer and a copy on
// the runtime stream of dst's device, which completes the get.
void getReplyHandler(void *vmsg) {
  auto *m = static_cast<GetReplyMsg *>(vmsg);
  GetCtx *ctx = m->ctx;
  if (ctx->stageDst) {
    ctx->bounce = stagingAcquire(m->bytes, "CmiGet");
    memcpy(ctx->bounce, m + 1, m->bytes);
    CmiFree(m);
    DeviceCopy c{};
    c.kind = kStagedGetDone;
    c.net = ctx;
    deviceIssue(ctx->dst, ctx->bounce, ctx->bytes,
                deviceOps()->runtimeStream(ctx->dstDev), c);
    return;
  }
  memcpy(ctx->dst, m + 1, m->bytes);
  getDone(ctx);
  CmiFree(m);
}

void getLocalDone(comm_backend::Status status) {
  getDone(static_cast<GetCtx *>(status.user_context));
}

// A put with signal's source may be reused (design 4.5).
struct PutCtx {
  CmiAttachRec *rec;
  CmiCounter local;
  CmiAttachmentRec *handle; // its in-flight count
  // a device put through the network (deviceEntryDone): its source's
  // registration, or null; and what the batch's completion issues (a
  // staged put: src is the pinned buffer its message is made from)
  SourceReg *reg;
  comm_backend::mr_t mr;
  const void *src;
  size_t bytes, offset;
};

// A put's source may be reused: a put with signal's local completion, or a
// staged put's message sent.
void putDone(PutCtx *ctx) {
  sourceRelease(ctx->reg);
  if (ctx->local != nullptr) contributeLocal(ctx->local, "CmiPut");
  ctx->handle->inFlight.fetch_sub(1, std::memory_order_release); // as getDone
  operationDone(ctx->rec);
  delete ctx;
}

void putLocalDone(comm_backend::Status status) {
  putDone(static_cast<PutCtx *>(status.user_context));
}

} // namespace

// ---------------------------------------------------------------------------
// Initialisation

void CmiRegionNodeInit(char **argv) {
  int limit = (int)kMaxCountersPerPe;
  if (CmiGetArgIntDesc(argv, "+counter_table", &limit,
                       "counters a PE may have at once (at most 65536)")) {
    if (limit < 1 || limit > (int)kMaxCountersPerPe)
      CmiAbort("+counter_table %d: the limit is between 1 and %u\n", limit,
               kMaxCountersPerPe);
  }
  g_counterLimit = (uint32_t)limit;
  size_t page = std::max<size_t>(CmiGetPageSize(), CMI_CACHE_LINE_SIZE);
  g_linesPerChunk = (uint32_t)(page / sizeof(CounterLine));
  uint32_t nchunks =
      (kMaxCountersPerPe + g_linesPerChunk - 1) / g_linesPerChunk;
  g_slotsPerChunk = (uint32_t)(page / sizeof(RegionSlot));
  uint32_t nslotChunks =
      (kMaxRegionsPerPe + g_slotsPerChunk - 1) / g_slotsPerChunk;
  int nranks = CmiMyNodeSize();
  g_slices = new CounterSlice[nranks];
  for (int r = 0; r < nranks; r++) {
    g_slices[r].chunks = new std::atomic<CounterLine *>[nchunks];
    for (uint32_t i = 0; i < nchunks; i++)
      g_slices[r].chunks[i].store(nullptr, std::memory_order_relaxed);
    g_slices[r].slotChunks = new std::atomic<RegionSlot *>[nslotChunks];
    for (uint32_t i = 0; i < nslotChunks; i++)
      g_slices[r].slotChunks[i].store(nullptr, std::memory_order_relaxed);
  }
  attachNodeInit();

  // Between processes: regions are registered for one-sided transfers when
  // the backend has them (RDMAInit has read +nordma), and a put carries its
  // signal in the network operation where the backend can.
  g_useRma = comm_backend::isRMACapable() && !CmiUseCopyBasedRDMA;
  g_usePutSignal = g_useRma && comm_backend::isPutSignalCapable();
  if (g_usePutSignal) {
    // the same kinds in the same order in every process, before the
    // start-up barrier that precedes any put
    g_putKinds[kSignalCounter] =
        comm_backend::registerPutSignalKind(counterSignalHandler, nullptr, nranks);
    g_putKinds[kSignalRegion] =
        comm_backend::registerPutSignalKind(regionSignalHandler, nullptr, nranks);
  }
  if (g_useRma &&
      comm_backend::getRMR(comm_backend::MR_NULL, nullptr, nullptr, 0) >
          CMI_TARGET_RKEY_BYTES)
    CmiAbort("regions: the backend's remote key takes %zu bytes, more than a "
             "target's %d\n",
             comm_backend::getRMR(comm_backend::MR_NULL, nullptr, nullptr, 0),
             CMI_TARGET_RKEY_BYTES);
  // Where the backend emulates the put with signal (the write, its delivery
  // completion, then a message), a put whose message, header included, fits
  // one eager send is quicker as that message.
  size_t eager = comm_backend::getMaxEagerBytes();
  int messageMax = 0;
  if (!comm_backend::isPutSignalNative() && eager > sizeof(PutDataMsg))
    messageMax = (int)std::min<size_t>(eager - sizeof(PutDataMsg), INT_MAX);
  CmiGetArgIntDesc(argv, "+put_message_max_bytes", &messageMax,
                   "between processes, a CmiPut of at most this many bytes "
                   "travels as one message with its signal (default 0 where "
                   "the put with signal is one network operation, else the "
                   "most that fits one eager message with its header)");
  if (messageMax < 0) messageMax = 0;
  g_putMessageMax = (size_t)messageMax;
  CmiGetArgDoubleDesc(argv, "+region_destroy_report_s", &g_destroyReportS,
                      "seconds after which a region's or counter's destroy "
                      "that is still waiting says what for, once (default "
                      "30; 0: never)");
  g_verbose = CmiGetArgFlagDesc(argv, "+region_verbose",
                                "say how a CmiPut to another process travels, "
                                "the first time each way is used, and each "
                                "time a shared-memory way is not used");
  // -1 where the backend takes no more handlers: CmiSignal then sends a
  // Converse message
  g_signalAm = comm_backend::registerAmHandler(signalAmHandler);
#if CMI_REGION_CHECKS
  CmiGetArgIntDesc(argv, "+region_test_completion_delay", &g_completionDelayUs,
                   "error-checking builds, for tests: microseconds a transfer "
                   "to another process waits in its completion before it is "
                   "counted, which widens the window a detach can race");
  CmiGetArgIntDesc(argv, "+region_test_registration_delay",
                   &g_registrationDelayMs,
                   "error-checking builds, for tests: milliseconds each "
                   "registration (attach) waits before it is sent; a notice "
                   "(detach) sent while a registration of its process waits "
                   "is sent right after it, unless +region_test_notice_first");
  g_noticeFirst = CmiGetArgFlagDesc(argv, "+region_test_notice_first",
                                    "error-checking builds, for tests: with "
                                    "+region_test_registration_delay, notices "
                                    "do not wait behind registrations");
  CmiGetArgIntDesc(argv, "+region_test_take_delay", &g_takeDelayMs,
                   "error-checking builds, for tests: milliseconds a PE "
                   "leaves its fired list (the counters host peers "
                   "completed) untaken from when it first finds it not "
                   "empty, so that the owner can act while an index is on "
                   "it");
  int refuseNode = -2;
  CmiGetArgIntDesc(argv, "+region_test_refuse_lci_device", &g_refuseLciDevice,
                   "error-checking builds, for tests: with "
                   "+region_test_refuse_device_reg, refuse device memory "
                   "only on this LCI device");
  if (CmiGetArgIntDesc(argv, "+region_test_refuse_device_reg", &refuseNode,
                       "error-checking builds, for tests: the network "
                       "refuses to register device memory in process N, or "
                       "in every process for -1 (not combined with "
                       "+region_test_refuse_region_reg)") &&
      (refuseNode == -1 || refuseNode == comm_backend::getMyNodeId()))
    comm_backend::setTestRegistrationRefuser(refuseDeviceMemory);
  refuseNode = -2;
  if (CmiGetArgIntDesc(argv, "+region_test_refuse_region_reg", &refuseNode,
                       "error-checking builds, for tests: the network "
                       "refuses to register the memory of regions created in "
                       "process N (CmiRegionCreate), or in every process for "
                       "-1; replaces +region_test_refuse_device_reg, the two "
                       "do not combine") &&
      (refuseNode == -1 || refuseNode == comm_backend::getMyNodeId())) {
    g_refuseRegions = true;
    comm_backend::setTestRegistrationRefuser(refuseRegionMemory);
  }
#endif
  deviceNodeInit(argv);
  shmNodeInit(argv, g_counterLimit, g_verbose);
}

void CmiRegionPeInit(void) {
  CpvInitialize(PeState *, regionPeState);
  CpvAccess(regionPeState) = new PeState();
  CpvAccess(regionPeState)->rank = CmiMyRank();
  CpvInitialize(int, regionFireHandlerIdx);
  CpvAccess(regionFireHandlerIdx) = CmiRegisterHandler(fireHandler);
  CpvInitialize(int, regionDoneHandlerIdx);
  CpvAccess(regionDoneHandlerIdx) = CmiRegisterHandler(doneHandler);
  CpvInitialize(int, regionPutDataHandlerIdx);
  CpvAccess(regionPutDataHandlerIdx) = CmiRegisterHandler(putDataHandler);
  CpvInitialize(int, regionGetRequestHandlerIdx);
  CpvAccess(regionGetRequestHandlerIdx) = CmiRegisterHandler(getRequestHandler);
  CpvInitialize(int, regionGetReplyHandlerIdx);
  CpvAccess(regionGetReplyHandlerIdx) = CmiRegisterHandler(getReplyHandler);
  CpvInitialize(int, regionSignalMsgHandlerIdx);
  CpvAccess(regionSignalMsgHandlerIdx) = CmiRegisterHandler(signalMsgHandler);
  attachPeInit();
}

size_t CmiRegionPutMessageMaxBytes(void) {
  // without a put with signal, every put to another process is a message
  return g_usePutSignal ? g_putMessageMax : SIZE_MAX;
}

void CmiRegionSetQdHook(CmiRegionQdFn fn) {
  g_qdHook.store(fn, std::memory_order_release);
}

// ---------------------------------------------------------------------------
// Counters (design 3.2, 4.2)

namespace {

void checkCounterArgs(CmiCounterAction action, int flags, const char *call) {
  checkFlags(flags, CMI_COUNTER_AUTO_REARM | CMI_COUNTER_CHECK_ROUNDS, call);
  switch (action.kind) {
  case CMI_ACTION_NONE:
    if (flags & CMI_COUNTER_AUTO_REARM)
      CmiAbort("%s: CMI_COUNTER_AUTO_REARM needs an action, which re-arms "
               "the counter as it starts\n", call);
    break;
  case CMI_ACTION_FN:
    if (action.fn == nullptr)
      CmiAbort("%s: a function action with no function\n", call);
    break;
  case CMI_ACTION_HANDLER:
    if (action.handler < 0)
      CmiAbort("%s: a handler action with handler %d\n", call,
               action.handler);
    break;
  default:
    CmiAbort("%s: unknown action kind %d\n", call, (int)action.kind);
  }
}

// A counter on this PE whose armed round has N curN and word contributions
// still expected, after roundsArmed rounds armed and roundsStarted started;
// sumArmed is what the word counts down from (design 10.2), so that the
// contributions it has already received, sumArmed - word, are landedBase.
CmiCounterRec *newCounter(CmiCounterAction action, int flags, int32_t word,
                          int32_t curN, uint32_t roundsArmed,
                          uint32_t roundsStarted, uint64_t sumArmed,
                          const char *call) {
  PeState *ps = peState();
  // host peers decrement this process's counters through the area (5.1)
  ensureCounterArea();
  uint32_t index;
  if (!ps->freeCounters.empty()) {
    index = ps->freeCounters.front();
    ps->freeCounters.pop_front();
  } else {
    if (ps->nextCounter >= g_counterLimit)
      CmiAbort("%s: PE %d already has %u counters, the limit "
               "(+counter_table, at most 65536)\n", call, CmiMyPe(),
               g_counterLimit);
    index = ps->nextCounter++;
  }
  CounterLine *L = allocLine(ps, index);

  auto *c = new CmiCounterRec();
  c->line = L;
  c->ownerPe = CmiMyPe();
  c->index = index;
  c->generation = L->generation.load(std::memory_order_relaxed);
  c->action = action;
  c->flags = flags;
  c->inTarget = false;
  c->curN = curN;
  c->roundsStarted = roundsStarted;
  c->roundsArmed = roundsArmed;
  c->sumArmed = sumArmed;
  c->sumStarted = 0;
  c->landedBase = (int64_t)sumArmed - word;
  c->expected = 0;
  c->state = ObjState::Live;
  c->destroyFlags = 0;
  c->recheck = false;
  c->done = nullptr;
  c->doneArg = nullptr;

  FireMsg *fire = nullptr;
  if (action.kind != CMI_ACTION_NONE) {
    if (ps->messages.size() <= index) ps->messages.resize(index + 1, nullptr);
    fire = ps->messages[index];
    if (fire == nullptr) {
      fire = static_cast<FireMsg *>(CmiAlloc(sizeof(FireMsg)));
      fire->rank = ps->rank;
      fire->index = index;
      CmiSetHandler(fire, CpvAccess(regionFireHandlerIdx));
      reinterpret_cast<CmiMessageHeader *>(fire)->messageSize = sizeof(FireMsg);
      ps->messages[index] = fire;
    }
    fire->generation = c->generation;
  }
  L->word.store(word, std::memory_order_relaxed);
  L->devMask.store(0, std::memory_order_relaxed);
  L->devPending.store(0, std::memory_order_relaxed);
  L->armedRounds.store(roundsArmed, std::memory_order_relaxed);
  L->fireMsg.store(fire, std::memory_order_relaxed);
  uint32_t lineFlags = kLineLive;
  if (flags & CMI_COUNTER_CHECK_ROUNDS) lineFlags |= kLineCheckRounds;
  if (fire != nullptr) lineFlags |= kLineHasAction;
  L->flags.store(lineFlags, std::memory_order_release);
  if (ps->counters.size() <= index) ps->counters.resize(index + 1, nullptr);
  ps->counters[index] = c;
  return c;
}

} // namespace

CmiCounter CmiCounterCreate(int32_t n, CmiCounterAction action, int flags) {
  checkCounterArgs(action, flags, "CmiCounterCreate");
  if (n < 1)
    CmiAbort("CmiCounterCreate: N is %d; a round needs at least one "
             "contribution\n", (int)n);
  return newCounter(action, flags, n, n, 1, 0, (uint64_t)n,
                    "CmiCounterCreate");
}

// Migrating a counter (Charm++'s migration of its owner, design 10.3): the
// state carries the word, N and the round counts. The contributions it has
// received and no started round has consumed stay created and not
// processed for QD (CmiCounterMove does not report them, as a destroy
// would), and
// the round that consumes them after CreateFrom processes them with its N.
int CmiCounterActionPending(CmiCounter c) {
  checkOwner(c->ownerPe, "CmiCounterActionPending", "counter");
  return actionPending(c) ? 1 : 0;
}

void CmiCounterMove(CmiCounter c, CmiCounterState *out) {
  checkOwner(c->ownerPe, "CmiCounterMove", "counter");
  if (out == nullptr)
    CmiAbort("CmiCounterMove: out is NULL, so the counter's state would be "
             "lost\n");
  if (c->state != ObjState::Live)
    CmiAbort("CmiCounterMove: counter %u of PE %d is being destroyed\n",
             c->index, c->ownerPe);
  for (CmiRegionRec *r : c->pairedRegions)
    if (r->state == ObjState::Live)
      CmiAbort("CmiCounterMove: counter %u of PE %d was paired in "
               "CmiTargetMake with region slot %u, which is not being "
               "destroyed; a put into it would decrement the counter. Call "
               "CmiRegionDestroy on the region first\n", c->index,
               c->ownerPe, r->slot);
  // the round's message is queued, or about to be: it names this counter
  if (actionPending(c))
    CmiAbort("CmiCounterMove: counter %u (generation %u) of PE %d, round %u: "
             "the round fired and its action has not started; call "
             "CmiCounterMove once it has (CmiCounterActionPending)\n", c->index,
             c->generation, c->ownerPe, c->roundsArmed);
  // the partial round's network writes, before the caller reads the data
  flushPending(c->line);
  out->word = c->line->word.load(std::memory_order_acquire);
  out->curN = c->curN;
  out->roundsArmed = c->roundsArmed;
  out->roundsStarted = c->roundsStarted;
  out->flags = c->flags |
               (c->action.kind != CMI_ACTION_NONE ? kStateHasAction : 0) |
               (c->inTarget ? kStateInTarget : 0);
  // the paired regions' destroys stop waiting for this counter's count
  std::vector<CmiRegionRec *> paired;
  paired.swap(c->pairedRegions);
  for (CmiRegionRec *r : paired) {
    auto &v = r->pairedCounters;
    v.erase(std::remove(v.begin(), v.end(), c), v.end());
  }
  completeCounter(c, false);
  for (CmiRegionRec *r : paired) tryCompleteRegion(r);
}

CmiCounter CmiCounterCreateFrom(const CmiCounterState *s,
                                CmiCounterAction action, int flags) {
  if (s == nullptr) CmiAbort("CmiCounterCreateFrom: the state is NULL\n");
  checkCounterArgs(action, flags, "CmiCounterCreateFrom");
  const int counterFlags = CMI_COUNTER_AUTO_REARM | CMI_COUNTER_CHECK_ROUNDS;
  bool hasAction = action.kind != CMI_ACTION_NONE;
  bool hadAction = (s->flags & kStateHasAction) != 0;
  // a state CmiCounterMove writes: N at least 1; the armed round either in
  // progress (a counter with no action is always so: its re-arm starts the
  // round before; so is one with CMI_COUNTER_AUTO_REARM, re-armed before
  // its action runs) with contributions still expected where there is an
  // action, or, with an action, complete and its action started
  uint32_t open = s->roundsArmed - s->roundsStarted;
  bool valid = (s->flags & ~(counterFlags | kStateHasAction | kStateInTarget)) == 0 &&
               s->curN >= 1 && s->roundsArmed >= 1 && open <= 1 &&
               s->word <= s->curN &&
               (hadAction ? (open == 1) == (s->word > 0) : open == 1) &&
               (!(s->flags & CMI_COUNTER_AUTO_REARM) || open == 1);
  if (!valid)
    CmiAbort("CmiCounterCreateFrom: not a state CmiCounterMove writes (word "
             "%d, N %d, rounds armed %u, started %u, flags 0x%x)\n",
             (int)s->word, (int)s->curN, s->roundsArmed, s->roundsStarted,
             (unsigned)s->flags);
  if ((s->flags & counterFlags) != flags)
    CmiAbort("CmiCounterCreateFrom: flags 0x%x, but the migrated counter "
             "had 0x%x; a counter keeps its flags\n", (unsigned)flags,
             (unsigned)(s->flags & counterFlags));
  // QD processes the contributions the counter carries with a round's
  // action, which a counter with no action does not have, and the reverse
  if (hasAction != hadAction)
    CmiAbort("CmiCounterCreateFrom: the migrated counter had %s, and this "
             "one would have %s; give it %s\n",
             hadAction ? "an action" : "no action",
             hasAction ? "one" : "none",
             hadAction ? "an action" : "CmiCounterActionNone()");
  CmiCounterRec *c = newCounter(action, flags, s->word, s->curN,
                                s->roundsArmed, s->roundsStarted,
                                open == 1 ? (uint64_t)s->curN : 0,
                                "CmiCounterCreateFrom");
  c->inTarget = (s->flags & kStateInTarget) != 0;
  return c;
}

void CmiCounterRearm(CmiCounter c, int32_t n) {
  checkOwner(c->ownerPe, "CmiCounterRearm", "counter");
  if (c->state != ObjState::Live)
    CmiAbort("CmiCounterRearm: counter %u of PE %d is being destroyed\n",
             c->index, c->ownerPe);
  if (c->flags & CMI_COUNTER_AUTO_REARM)
    CmiAbort("CmiCounterRearm: counter %u of PE %d re-arms itself "
             "(CMI_COUNTER_AUTO_REARM)\n", c->index, c->ownerPe);
  if (n < 1)
    CmiAbort("CmiCounterRearm: N is %d; a round needs at least one "
             "contribution\n", (int)n);
  if (c->action.kind == CMI_ACTION_NONE) {
    int32_t v = c->line->word.load(std::memory_order_acquire);
    if (v > 0)
      CmiAbort("CmiCounterRearm: counter %u (generation %u) of PE %d, round "
               "%u: re-armed while %d contributions of the round are still "
               "expected\n", c->index, c->generation, c->ownerPe,
               c->roundsArmed, (int)v);
    c->roundsStarted = c->roundsArmed;
    c->sumStarted = c->sumArmed;
  } else if (c->roundsStarted != c->roundsArmed) {
    // the round's message would be queued a second time (design 4.2)
    CmiAbort("CmiCounterRearm: counter %u (generation %u) of PE %d, round %u: "
             "re-armed before the round's action started; re-arm in the "
             "action or after it\n", c->index, c->generation, c->ownerPe,
             c->roundsArmed);
  }
  rearmInternal(c, n);
}

// A counter with no action fed by network writes into device memory is
// flushed when its owner PE reads the round complete.
int32_t CmiCounterValue(CmiCounter c) {
  checkOwner(c->ownerPe, "CmiCounterValue", "counter");
  int32_t v = c->line->word.load(std::memory_order_acquire);
  if (v <= 0 && c->action.kind == CMI_ACTION_NONE) flushPending(c->line);
  return v;
}

// A contribution the owner PE makes itself (Charm++: a put it staged in a
// message, applied at the owner; the source completion of such a put on the
// origin's local counter). It is counted as a contribution within the
// owner's process (design 4.8, 5.3): created(k) for a counter with an
// action, processed with its round; with no action it has landed when the
// call returns, and is not counted. It raises the count a destroy waits for
// as it raises landedOf(), so that it cannot make up for a contribution a
// notice reported that is still in flight.
void CmiCounterContribute(CmiCounter c, int32_t k) {
  checkOwner(c->ownerPe, "CmiCounterContribute", "counter");
  if (c->state != ObjState::Live)
    CmiAbort("CmiCounterContribute: counter %u of PE %d is being destroyed\n",
             c->index, c->ownerPe);
  if (k < 1)
    CmiAbort("CmiCounterContribute: a contribution of weight %d to counter %u "
             "of PE %d; the weight is at least 1\n", (int)k, c->index,
             c->ownerPe);
  if (c->action.kind != CMI_ACTION_NONE) qdCount(k, 0);
  c->expected += (uint64_t)k;
  // the count check of a target's counter; a counter never named in a
  // target is a local counter, not checked (as CmiPut's local)
  contribute(c->line, k, "CmiCounterContribute", c->inTarget);
}

// The network writes into device regions that the counted contributions made
// are flushed before the count is returned: each arrival records its
// devices in devPending before its decrement (counterSignalHandler), and
// landedOf's acquire load of the word synchronizes with the decrement of
// every contribution it counts.
int64_t CmiCounterLanded(CmiCounter c) {
  checkOwner(c->ownerPe, "CmiCounterLanded", "counter");
  int64_t n = landedOf(c);
  flushPending(c->line);
  return n;
}

void CmiCounterDestroy(CmiCounter c, int flags, CmiDoneFn done, void *arg) {
  checkOwner(c->ownerPe, "CmiCounterDestroy", "counter");
  checkFlags(flags, CMI_DESTROY_DETACH_ALL, "CmiCounterDestroy");
  if (c->state != ObjState::Live)
    CmiAbort("CmiCounterDestroy: counter %u of PE %d is already being "
             "destroyed\n", c->index, c->ownerPe);
  c->state = ObjState::Destroying;
  c->destroyFlags = flags;
  c->done = done;
  c->doneArg = arg;
  if (flags & CMI_DESTROY_DETACH_ALL) requestDetachAll(c->balance, entryOf(c));
  PeState *ps = peState();
  uint32_t index = c->index, gen = c->generation;
  tryCompleteCounter(c);
  if (ps->counters[index] != nullptr && ps->counters[index]->generation == gen)
    scheduleReport(ObjKind::Counter, index, gen);
}

// ---------------------------------------------------------------------------
// Regions

CmiRegion CmiRegionCreate(void *base, size_t bytes, CmiMemKind kind, int devId,
                          int flags) {
  checkFlags(flags, 0, "CmiRegionCreate");
  if (base == nullptr || bytes == 0)
    CmiAbort("CmiRegionCreate: a region needs memory (base %p, %zu bytes)\n",
             base, bytes);
  checkMemory(base, bytes, kind, devId, "CmiRegionCreate");
  PeState *ps = peState();
  // the region slots, with the landed counts of puts without a counter, are
  // in the area (5.1)
  ensureCounterArea();
  uint32_t slot;
  if (!ps->freeRegions.empty()) {
    slot = ps->freeRegions.front();
    ps->freeRegions.pop_front();
  } else {
    if (ps->regions.size() >= kMaxRegionsPerPe)
      CmiAbort("CmiRegionCreate: PE %d already has %u regions, the limit\n",
               CmiMyPe(), kMaxRegionsPerPe);
    slot = (uint32_t)ps->regions.size();
    ps->regions.push_back(nullptr);
    ps->regionGen.push_back(0);
  }
  // the previous region in the slot completed its destroy only once its
  // puts had landed; the generation is already this region's
  RegionSlot *rs = allocSlot(ps, slot);
  rs->landed.store(0, std::memory_order_relaxed);
  // as CmiTargetMake's devMask: no flag work where the table has no flush
  rs->flush.store(kind == CMI_MEM_DEVICE && deviceOps() != nullptr &&
                          deviceOps()->flushRemoteWrites != nullptr
                      ? kSlotDevice
                      : 0,
                  std::memory_order_relaxed);
  rs->generation.store(ps->regionGen[slot], std::memory_order_release);
  auto *r = new CmiRegionRec();
  r->base = base;
  r->bytes = bytes;
  r->kind = kind;
  r->devId = devId;
  r->runtimeAllocated = false;
  r->inArena = false;
  r->ownerPe = CmiMyPe();
  r->slot = slot;
  r->generation = ps->regionGen[slot];
  r->mr = comm_backend::MR_NULL;
  memset(r->rkey, 0, sizeof(r->rkey));
  // A device region is registered only where the network has put with
  // signal: without it, device puts and gets to another process are staged
  // through host memory (deviceVia) and no transfer uses the rkey.
  if (g_useRma && CmiNumNodes() > 1 &&
      (kind != CMI_MEM_DEVICE || g_usePutSignal)) {
    // registered once, on the network device of this PE that the rkey
    // names (design 6; GPUDirect for device memory). Refused, the region has
    // no rkey: other processes send puts and gets as messages, or stage
    // device ones (putRemote, CmiGet, deviceVia).
    r->mr = comm_backend::registerMemory(base, bytes);
    char why[comm_backend::kRegistrationErrorBytes];
    why[0] = '\0';
#if CMI_REGION_CHECKS
    g_refusingRegion = g_refuseRegions;
#endif
    bool exported = comm_backend::tryGetRMR(
        r->mr, base, r->rkey, sizeof(r->rkey), why, sizeof(why));
#if CMI_REGION_CHECKS
    g_refusingRegion = false;
#endif
    if (!exported) {
      comm_backend::deregisterMemory(r->mr);
      r->mr = comm_backend::MR_NULL;
      int k = g_regionRefusals.fetch_add(1, std::memory_order_relaxed) + 1;
      if (noticeDue(g_regionRefusedWarned))
        CmiError("Reconverse> regions: CmiRegionCreate on PE %d: the network "
                 "refused to register %s memory at %p (%zu bytes): %s; %s "
                 "from other processes to this region %s (region %d refused "
                 "in this process)\n",
                 CmiMyPe(), kind == CMI_MEM_DEVICE ? "device" : "host", base,
                 bytes, why,
                 kind == CMI_MEM_DEVICE ? "device puts and gets" : "puts and gets",
                 kind == CMI_MEM_DEVICE ? "are staged through host memory"
                                        : "travel as messages",
                 k);
    }
  }
  r->expectedUncounted = 0;
  r->devHandleState = 0;
  memset(r->devHandle, 0, sizeof(r->devHandle));
  r->devOffset = 0;
  r->devKey = 0;
  r->state = ObjState::Live;
  r->destroyFlags = 0;
  r->recheck = false;
  r->done = nullptr;
  r->doneArg = nullptr;
  ps->regions[slot] = r;
  return r;
}

void *CmiRegionAlloc(size_t bytes, CmiMemKind kind, int devId, int flags,
                     CmiRegion *out) {
  checkFlags(flags, 0, "CmiRegionAlloc");
  if (out == nullptr)
    CmiAbort("CmiRegionAlloc: out is NULL, so the region would have no "
             "handle to destroy it with\n");
  if (bytes == 0) CmiAbort("CmiRegionAlloc: a region of 0 bytes\n");
  if (kind == CMI_MEM_DEVICE) {
    void *base = needDeviceOps("CmiRegionAlloc")->allocDevice(bytes, devId);
    if (base == nullptr)
      CmiAbort("CmiRegionAlloc: could not allocate %zu bytes on device %d\n",
               bytes, devId);
    CmiRegion r = CmiRegionCreate(base, bytes, kind, devId, flags);
    r->runtimeAllocated = true;
    *out = r;
    return base;
  }
  checkMemory(nullptr, 0, kind, devId, "CmiRegionAlloc");
  // where the process has host peers, from the region arena, which they
  // map: they copy into it directly (design 6). Ordinary memory otherwise,
  // or when the arena is full or its memory could not be reserved.
  void *base = arenaAlloc(bytes);
  bool inArena = base != nullptr;
  if (base == nullptr)
    base = alignedAlloc(CMI_CACHE_LINE_SIZE, bytes, "CmiRegionAlloc");
  CmiRegion r = CmiRegionCreate(base, bytes, kind, devId, flags);
  r->runtimeAllocated = true;
  r->inArena = inArena;
  *out = r;
  return base;
}

int CmiRegionAddPiece(CmiRegion r, size_t offset, size_t bytes,
                      const CmiLayout *layout, int flags) {
  checkOwner(r->ownerPe, "CmiRegionAddPiece", "region");
  checkFlags(flags, CMI_PIECE_VARSIZE, "CmiRegionAddPiece");
  if (r->state != ObjState::Live)
    CmiAbort("CmiRegionAddPiece: the region is being destroyed\n");
  if (layout != nullptr)
    CmiAbort("CmiRegionAddPiece: strided pieces (a layout) are not "
             "implemented yet\n");
  if (flags & CMI_PIECE_VARSIZE)
    CmiAbort("CmiRegionAddPiece: variable-size pieces (CMI_PIECE_VARSIZE) "
             "are not implemented yet\n");
  if (bytes == 0 || offset > r->bytes || bytes > r->bytes - offset)
    CmiAbort("CmiRegionAddPiece: a piece of %zu bytes at offset %zu does not "
             "fit in a region of %zu bytes\n", bytes, offset, r->bytes);
  r->pieces.push_back({offset, bytes});
  return (int)r->pieces.size() - 1;
}

// The slot's count of the puts without a counter that landed from other
// processes (design 10.2): the network's (regionSignalHandler,
// putDataHandler) and a host peer's through the area (putSameHost), each
// incremented with release after the data is in place.
// Into a device region, the network's puts are flushed before the count is
// returned. regionSignalHandler sets kSlotFlushPending before it raises the
// count, so the load of the flag after the acquire load of the count sees
// the flag of every network put the count includes, unless an earlier call
// on this PE cleared it, and that call's flush came after the put's arrival.
// The flag is cleared before the flush, so that an arrival after the clear
// sets it again for the next call.
uint64_t CmiRegionLandedUncounted(CmiRegion r) {
  checkOwner(r->ownerPe, "CmiRegionLandedUncounted", "region");
  RegionSlot *rs = regionSlotOf(peState()->rank, r->slot);
  uint64_t n = rs->landed.load(std::memory_order_acquire);
  if ((rs->flush.load(std::memory_order_relaxed) & kSlotFlushPending) &&
      (rs->flush.fetch_and(~kSlotFlushPending, std::memory_order_acq_rel) &
       kSlotFlushPending)) {
    const CmiDeviceOps *ops = deviceOps();
    if (ops != nullptr && ops->flushRemoteWrites != nullptr)
      ops->flushRemoteWrites(r->devId);
  }
  return n;
}

size_t CmiRegionPieceLength(CmiRegion r, int piece) {
  (void)r;
  (void)piece;
  CmiAbort("CmiRegionPieceLength: variable-size pieces are not implemented "
           "yet\n");
}

void CmiRegionDestroy(CmiRegion r, int flags, CmiDoneFn done, void *arg) {
  checkOwner(r->ownerPe, "CmiRegionDestroy", "region");
  checkFlags(flags, CMI_DESTROY_DETACH_ALL, "CmiRegionDestroy");
  if (r->state != ObjState::Live)
    CmiAbort("CmiRegionDestroy: the region is already being destroyed\n");
  r->state = ObjState::Destroying;
  r->destroyFlags = flags;
  r->done = done;
  r->doneArg = arg;
  if (flags & CMI_DESTROY_DETACH_ALL) requestDetachAll(r->balance, entryOf(r));
  PeState *ps = peState();
  uint32_t slot = r->slot, gen = r->generation;
  tryCompleteRegion(r);
  if (ps->regions[slot] != nullptr && ps->regions[slot]->generation == gen)
    scheduleReport(ObjKind::Region, slot, gen);
}

// ---------------------------------------------------------------------------
// Targets

namespace {

// A device region's IPC handle, for host peers: made once, of
// the allocation's base, never of an interior pointer (HIP). A failure is no
// error: the region's targets carry no handle, and host peers take no device
// path to it. A region that runs past its allocation (over two adjacent
// allocations) gets no handle: the mapping covers only the first.
void exportDeviceHandle(CmiRegionRec *r) {
  const CmiDeviceOps *ops = deviceOps();
  uintptr_t base = 0;
  size_t allocBytes = 0;
  r->devHandleState = -1;
  if (ops->deviceKey != nullptr) r->devKey = ops->deviceKey(r->devId);
  if (ops->allocationBase == nullptr || ops->ipcGetHandle == nullptr ||
      ops->ipcOpen == nullptr || ops->ipcClose == nullptr ||
      ops->allocationBase(r->base, &base, &allocBytes) != 0 ||
      base > (uintptr_t)r->base ||
      (uintptr_t)r->base - base > allocBytes ||
      r->bytes > allocBytes - ((uintptr_t)r->base - base) ||
      ops->ipcGetHandle(r->devHandle, (const void *)base) != 0)
    return;
  r->devOffset = (uint64_t)((uintptr_t)r->base - base);
  r->devHandleState = 1;
}

} // namespace

CmiTarget CmiTargetMake(CmiRegion r, int piece, CmiCounter c) {
  if (r == nullptr && c == nullptr)
    CmiAbort("CmiTargetMake: a target needs a region, a counter or both\n");
  if (r != nullptr) checkOwner(r->ownerPe, "CmiTargetMake", "region");
  if (c != nullptr) checkOwner(c->ownerPe, "CmiTargetMake", "counter");
  if ((r && r->state != ObjState::Live) || (c && c->state != ObjState::Live))
    CmiAbort("CmiTargetMake: the %s is being destroyed\n",
             (r && r->state != ObjState::Live) ? "region" : "counter");
  CmiTarget t;
  memset(&t, 0, sizeof(t));
  t.magic = CMI_TARGET_MAGIC;
  t.ownerNode = CmiMyNode();
  t.ownerPe = CmiMyPe();
  t.ownerPid = processId();
  if (r != nullptr) {
    size_t offset = 0, bytes = r->bytes;
    if (piece != CMI_PIECE_ALL) {
      if (piece < 0 || piece >= (int)r->pieces.size())
        CmiAbort("CmiTargetMake: piece %d of a region with %zu pieces\n",
                 piece, r->pieces.size());
      offset = r->pieces[piece].offset;
      bytes = r->pieces[piece].bytes;
    }
    t.flags |= kTargetHasRegion;
    t.memKind = (uint16_t)r->kind;
    t.regionSlot = r->slot;
    t.regionGen = r->generation;
    t.pieceAddr = (uint64_t)(uintptr_t)((char *)r->base + offset);
    t.pieceDisp = offset;
    t.pieceBytes = bytes;
    if (r->mr != comm_backend::MR_NULL) {
      t.flags |= kTargetHasRkey;
      memcpy(t.rkey, r->rkey, sizeof(t.rkey));
    }
    if (r->inArena) t.flags |= kTargetInArena;
    t.sigKind = kSignalRegion;
    t.sigValue = (uint16_t)r->slot;
  }
  if (c != nullptr) {
    c->inTarget = true;
    // network writes into this device region flush at the counter's firing
    if (r != nullptr && r->kind == CMI_MEM_DEVICE &&
        deviceOps()->flushRemoteWrites != nullptr)
      c->line->devMask.fetch_or(devBit(r->devId), std::memory_order_relaxed);
    t.flags |= kTargetHasCounter;
    if (c->action.kind != CMI_ACTION_NONE) t.flags |= kTargetQdCounted;
    t.counterIndex = c->index;
    t.counterGen = c->generation;
    t.sigKind = kSignalCounter;
    t.sigValue = (uint16_t)c->index;
  }
  // a line or region slot made before the area existed stays private: host
  // peers then use the network
  if ((r == nullptr || inCounterArea(regionSlotOf(peState()->rank, r->slot))) &&
      (c == nullptr || inCounterArea(c->line)))
    t.flags |= kTargetCountShared;
  // a device region's handle, only where host peers can use it: they need
  // the shared counter area (+ipc)
  if (r != nullptr && r->kind == CMI_MEM_DEVICE &&
      (t.flags & kTargetCountShared)) {
    if (r->devHandleState == 0) exportDeviceHandle(r);
    t.devKey = r->devKey;
    if (r->devHandleState == 1) {
      t.flags |= kTargetHasDevHandle;
      memcpy(t.devHandle, r->devHandle, sizeof(t.devHandle));
      t.devOffset = r->devOffset;
    }
  }
  if (r != nullptr && c != nullptr &&
      std::find(r->pairedCounters.begin(), r->pairedCounters.end(), c) ==
          r->pairedCounters.end()) {
    r->pairedCounters.push_back(c);
    c->pairedRegions.push_back(r);
  }
  return t;
}

// ---------------------------------------------------------------------------
// The data paths (design 5.2, 6)

namespace {

CmiAttachmentRec *checkHandle(CmiAttachment a, const char *call) {
  checkAttachment(a, call);
  return a;
}

[[noreturn]] void abortDetachedByOwner(const CmiAttachmentRec *a,
                                       const char *call) {
  CmiAbort("%s: the owner, PE %d, destroyed this target's %s and detached "
           "this process. %s\n", call, a->target.ownerPe,
           (a->target.flags & kTargetHasRegion) ? "region" : "counter",
           kReadinessAdvice);
}

// Within the owner's process: a registration the owner ended (its destroy
// with CMI_DESTROY_DETACH_ALL, or an attach to an object already destroyed)
// is refused in every build (design 11). A destroy that completes between
// this check and the copy is the application's error, and is not caught.
void checkLocalState(CmiAttachmentRec *a, const char *call) {
  if (a->rec->state.load(std::memory_order_acquire) ==
      (int)AttachState::DetachedByOwner)
    abortDetachedByOwner(a, call);
}

// To another process: the transfer is counted in flight before it looks at
// the registration's state, and the owner's detach request sets the state
// before it looks at the count (detachRequestHandler, oweNotice), all
// seq_cst. Either the detach sees this transfer and its notice waits for
// it, or this transfer sees the detach and aborts, in every build, without
// issuing anything. So no transfer is counted after the notice is sent, and
// only one completion can see the notice waiting. The caller ends the
// transfer with operationDone: at its local completion, or right after the
// send for one that a message carries. A device copy within the process is
// counted the same way, until its completion (deviceTransfer).
CmiAttachRec *beginRemote(CmiAttachmentRec *a, const char *call) {
  CmiAttachRec *rec = a->rec;
  rec->outstanding.fetch_add(1, std::memory_order_seq_cst);
  if (rec->state.load(std::memory_order_seq_cst) ==
      (int)AttachState::DetachedByOwner)
    abortDetachedByOwner(a, call);
  return rec;
}

bool isLocal(const CmiTarget &t) { return t.ownerNode == CmiMyNode(); }

// One more contribution through this attachment, for its detach notice
// (design 10.2); returns how many there have been.
uint64_t counted(CmiAttachmentRec *a) {
  return a->contributions.fetch_add(1, std::memory_order_relaxed) + 1;
}

// The target's counter, in this process or through a host peer's mapping
// of the owner's area, checked against the target's generation in every
// build: the check reads the line the contribution writes next. k is this
// contribution's number through the attachment.
void checkLineLive(const CounterLine *L, const CmiTarget &t,
                   const char *call) {
  if (L == nullptr ||
      !(L->flags.load(std::memory_order_acquire) & kLineLive) ||
      L->generation.load(std::memory_order_relaxed) != t.counterGen)
    CmiAbort("%s: counter %u (generation %u) of PE %d was destroyed; this "
             "target is stale. %s\n", call, t.counterIndex, t.counterGen,
             t.ownerPe, kReadinessAdvice);
}

CounterLine *checkLine(CounterLine *L, const CmiTarget &t, uint64_t k,
                       const char *call) {
  checkLineLive(L, t, call);
#if CMI_REGION_CHECKS
  // the k-th contribution through one attachment needs round k armed
  if (L->flags.load(std::memory_order_relaxed) & kLineCheckRounds) {
    uint32_t armed = L->armedRounds.load(std::memory_order_acquire);
    if (k > armed)
      abortReadiness(call, L, t.ownerPe,
                     "this attachment's contribution %llu arrived while the "
                     "owner had armed %u rounds, so it would count in place "
                     "of another origin's", (unsigned long long)k, armed);
  }
#else
  (void)k;
#endif
  return L;
}

CounterLine *liveLine(CmiAttachmentRec *a, uint64_t k, const char *call) {
  const CmiTarget &t = a->target;
  return checkLine(lineOf(CmiRankOf(t.ownerPe), t.counterIndex), t, k, call);
}

// The target's region checked against the target's generation in every
// build: one load of the slot's generation, which the destroy changes before
// it deregisters or frees the memory. A destroy that completes between this
// check and the copy is the application's error. rs is the slot in this
// process (liveRegionHere), or a host peer's mapping of it in the owner's
// area.
void checkRegionSlot(const RegionSlot *rs, const CmiTarget &t,
                     const char *call) {
  if (rs == nullptr ||
      rs->generation.load(std::memory_order_acquire) != t.regionGen)
    CmiAbort("%s: region slot %u (generation %u) of PE %d was destroyed; "
             "this target is stale. %s\n", call, t.regionSlot, t.regionGen,
             t.ownerPe, kReadinessAdvice);
}

// The target's region, in this process.
void liveRegionHere(const CmiTarget &t, const char *call) {
  checkRegionSlot(regionSlotOf(CmiRankOf(t.ownerPe), t.regionSlot), t, call);
}

} // namespace

void cmi_region::checkLiveAtCompletion(const CmiTarget &t, CounterLine *L,
                                       const RegionSlot *peerSlot,
                                       const char *call) {
  if (peerSlot != nullptr) checkRegionSlot(peerSlot, t, call);
  else liveRegionHere(t, call);
  if (L != nullptr) checkLineLive(L, t, call);
}

namespace {

// QD (design 4.8), created when issued: a contribution to a counter with an
// action is processed with its round; one to another process, into a
// counter with no action or a put without a counter, where it lands. Within
// a process, and from a host peer through shared memory (sameHost), a
// contribution with no round to wait for has landed when the call returns,
// and is not counted.
void qdIssued(const CmiTarget &t, bool contributes, CmiCounter local,
              bool sameHost = false) {
  if (contributes &&
      ((!isLocal(t) && !sameHost) || (t.flags & kTargetQdCounted) != 0))
    qdCount(1, 0);
  if (local != nullptr && local->action.kind != CMI_ACTION_NONE) qdCount(1, 0);
}

void showPath(Path path, size_t bytes, const CmiTarget &t) {
  if (!g_verbose || g_pathShown[path].exchange(true)) return;
  switch (path) {
  case kPathPutSignal:
    CmiPrintf("Reconverse> regions: a %zu-byte CmiPut to process %d travels "
              "as a put with signal\n", bytes, t.ownerNode);
    break;
  case kPathPutMessage: {
    // the comparison the backend makes (issueAm) with the same limit
    size_t message = sizeof(PutDataMsg) + bytes;
    CmiPrintf("Reconverse> regions: a %zu-byte CmiPut to process %d travels "
              "in one message with its signal (%zu bytes, %s)\n", bytes,
              t.ownerNode, message,
              message <= comm_backend::getMaxEagerBytes() ? "eager"
                                                          : "rendezvous");
    break;
  }
  case kPathSignalMessage:
    CmiPrintf("Reconverse> regions: a CmiSignal to process %d travels in an "
              "active message\n", t.ownerNode);
    break;
  case kPathSignalShared:
    CmiPrintf("Reconverse> regions: a CmiSignal to process %d decrements the "
              "counter through shared memory\n", t.ownerNode);
    break;
  case kPathPutArena:
    CmiPrintf("Reconverse> regions: a %zu-byte CmiPut to process %d travels "
              "through shared memory (region arena)\n", bytes, t.ownerNode);
    break;
  case kPathGetArena:
    CmiPrintf("Reconverse> regions: a %zu-byte CmiGet from process %d reads "
              "through shared memory (region arena)\n", bytes, t.ownerNode);
    break;
  case kPathPutXpmem:
    CmiPrintf("Reconverse> regions: a %zu-byte CmiPut to process %d travels "
              "through xpmem\n", bytes, t.ownerNode);
    break;
  case kPathGetXpmem:
    CmiPrintf("Reconverse> regions: a %zu-byte CmiGet from process %d reads "
              "through xpmem\n", bytes, t.ownerNode);
    break;
  case kPathPutDeviceIpc:
    CmiPrintf("Reconverse> regions: a %zu-byte device CmiPut to process %d "
              "copies through a CUDA or HIP IPC mapping\n", bytes, t.ownerNode);
    break;
  case kPathGetDeviceIpc:
    CmiPrintf("Reconverse> regions: a %zu-byte device CmiGet from process %d "
              "copies through a CUDA or HIP IPC mapping\n", bytes, t.ownerNode);
    break;
  case kPathPutDeviceSignal:
    CmiPrintf("Reconverse> regions: a %zu-byte device CmiPut to process %d "
              "travels as a put with signal into device memory, issued once "
              "the stream's work has completed\n", bytes, t.ownerNode);
    break;
  case kPathGetDeviceRdma:
    CmiPrintf("Reconverse> regions: a %zu-byte device CmiGet from process %d "
              "reads device memory through the network, issued once the "
              "stream's work has completed\n", bytes, t.ownerNode);
    break;
  case kPathPutDeviceStaged:
    CmiPrintf("Reconverse> regions: a %zu-byte device CmiPut to process %d "
              "is staged through host memory: a copy to pinned memory on the "
              "stream, a message, and the owner's copy into the region\n",
              bytes, t.ownerNode);
    break;
  case kPathGetDeviceStaged:
    CmiPrintf("Reconverse> regions: a %zu-byte device CmiGet from process %d "
              "is staged through host memory: a request once the stream's "
              "work has completed, the owner's copy out of the region, and "
              "a reply\n", bytes, t.ownerNode);
    break;
  default:
    break;
  }
}

void checkPutMessageBytes(size_t bytes);
void checkGetMessageBytes(size_t bytes) {
  if (bytes > (size_t)INT_MAX - sizeof(GetReplyMsg))
    CmiAbort("CmiGet: a get of %zu bytes from another process travels in one "
             "message here, and a message holds at most %zu bytes of data; "
             "split the get\n", bytes, (size_t)INT_MAX - sizeof(GetReplyMsg));
}
void sendPutMessage(const CmiTarget &t, size_t offset, const void *src,
                    size_t bytes);

void putRemote(CmiAttachmentRec *a, CmiAttachRec *rec, size_t offset,
               const void *src, size_t bytes, CmiCounter local) {
  const CmiTarget &t = a->target;
  if (g_usePutSignal && (t.flags & kTargetHasRkey) && bytes > g_putMessageMax) {
    showPath(kPathPutSignal, bytes, t);
    // in flight through this handle until its local completion, which may
    // run inside the issue (a put the backend copies into a packet)
    a->inFlight.fetch_add(1, std::memory_order_relaxed);
    comm_backend::issueRputSignal(
        CmiNodeToGlobal(t.ownerNode), src, bytes, comm_backend::MR_NULL,
        (uintptr_t)(t.pieceDisp + offset), const_cast<uint8_t *>(t.rkey),
        CmiRankOf(t.ownerPe), g_putKinds[t.sigKind], t.sigValue, putLocalDone,
        new PutCtx{rec, local, a, nullptr, comm_backend::MR_NULL, nullptr, 0, 0});
    return;
  }
  checkPutMessageBytes(bytes);
  showPath(kPathPutMessage, bytes, t);
  sendPutMessage(t, offset, src, bytes);
  if (local != nullptr) contributeLocal(local, "CmiPut");
  operationDone(rec);
}

void checkPutMessageBytes(size_t bytes) {
  if (bytes > (size_t)INT_MAX - sizeof(PutDataMsg))
    CmiAbort("CmiPut: a put of %zu bytes to another process travels in one "
             "message here, and a message holds at most %zu bytes of data; "
             "split the put\n", bytes, (size_t)INT_MAX - sizeof(PutDataMsg));
}

void sendPutMessage(const CmiTarget &t, size_t offset, const void *src,
                    size_t bytes) {
  int size = (int)(sizeof(PutDataMsg) + bytes);
  auto *m = static_cast<PutDataMsg *>(CmiAlloc(size));
  m->pieceAddr = t.pieceAddr;
  m->offset = offset;
  m->bytes = bytes;
  m->regionSlot = t.regionSlot;
  m->regionGen = t.regionGen;
  m->counterIndex = t.counterIndex;
  m->counterGen = t.counterGen;
  m->flags = t.flags;
  m->pad = 0;
  m->fromPe = CmiMyPe();
  memcpy(m + 1, src, bytes);
  CmiSetHandler(m, CpvAccess(regionPutDataHandlerIdx));
  CmiSyncSendAndFree(t.ownerPe, size, m);
}

// A host peer's put (design 5.2 (b), 6): one copy into the piece through
// this process's mapping, then the decrement of the counter's line in the
// owner's area, or, with no counter, the region slot's landed count there.
// It is complete when it returns, as within a process, so QD counts it as
// within a process, and the source may be reused at once. Before the copy,
// the region's generation in the owner's area is checked, as within the
// owner's process (liveRegionHere). For the owner's detach request it is a
// transfer to another process, in flight from beginRemote to operationDone:
// the request either waits for it or makes it abort.
void putSameHost(CmiAttachmentRec *a, size_t offset, const void *src,
                 size_t bytes, CmiCounter local) {
  const CmiTarget &t = a->target;
  bool hasCounter = (t.flags & kTargetHasCounter) != 0;
  CmiAttachRec *rec = beginRemote(a, "CmiPut");
  showPath(a->peerData == kDataXpmem ? kPathPutXpmem : kPathPutArena, bytes, t);
  uint64_t k = counted(a);
  checkRegionSlot(a->peerSlot, t, "CmiPut");
  CounterLine *L = hasCounter ? checkLine(a->peerLine, t, k, "CmiPut") : nullptr;
  qdIssued(t, hasCounter, local, true);
  memcpy(a->peerPiece + offset, src, bytes);
  if (L != nullptr) contributePeer(L, a->peerFired, t, "CmiPut");
  else a->peerSlot->landed.fetch_add(1, std::memory_order_release);
  operationDone(rec);
  if (local != nullptr) contributeLocal(local, "CmiPut");
}

// A device put or get (design 8.2): checked as one within the process is,
// or, from a host peer (peer), as one through shared memory is (putSameHost),
// then issued on stream; its counter and local are decremented at its
// batch's completion (conv-region-device.cpp), a host peer's through the
// owner's area. Until then it is in flight on the handle and on the
// registration, so that a detach notice waits for it (and the registration's
// IPC mapping stays open), and created for QD. A host peer's put without a
// counter is counted on the handle for the notice, as through shared memory.
void deviceTransfer(CmiAttachmentRec *a, void *dst, const void *src,
                    size_t bytes, bool put, CmiCounter local, void *stream,
                    const char *call, bool peer = false) {
  const CmiTarget &t = a->target;
  needDeviceOps(call);
  CmiAttachRec *rec = beginRemote(a, call);
  bool hasCounter = put && (t.flags & kTargetHasCounter) != 0;
  CounterLine *L = nullptr;
  if (peer) {
    showPath(put ? kPathPutDeviceIpc : kPathGetDeviceIpc, bytes, t);
    uint64_t k = put ? counted(a) : 0;
    checkRegionSlot(a->peerSlot, t, call);
    if (hasCounter) L = checkLine(a->peerLine, t, k, call);
  } else {
    liveRegionHere(t, call);
    if (hasCounter) L = liveLine(a, counted(a), call);
  }
  qdIssued(t, hasCounter, local, peer);
  a->inFlight.fetch_add(1, std::memory_order_relaxed);
  deviceIssue(dst, src, bytes, stream, DeviceCopy{L, local, a, rec, put, peer});
}

// A device put to another process through the network (design 8.2 (c)):
// counted, checked and created for QD as a put with signal is (CmiPut's
// host path), then deferred as a batch entry on stream, so that the write
// starts after the work queued there; the batch's completion issues it
// (deviceEntryDone), and its local completion ends it (putLocalDone).
// Staged: src is copied on stream into a pinned buffer at the call, and the
// batch's completion sends the put message from it, which ends the put
// (putDone). A 0-byte put has nothing to wait for: it is the put message at
// the call. CMI_REGION_EUNSUPPORTED, with nothing done, for device memory
// as src whose allocation cannot be found (sourceAcquire); staged for one
// whose registration the network refused.
int putDeviceNetwork(CmiAttachmentRec *a, size_t offset, const void *src,
                     size_t bytes, CmiCounter local, void *stream,
                     bool staged) {
  const CmiTarget &t = a->target;
  comm_backend::mr_t mr = comm_backend::MR_NULL;
  SourceReg *reg = nullptr;
  if (staged) {
    checkPutMessageBytes(bytes);
  } else if (bytes > 0) {
    checkLocalState(a, "CmiPut");
    bool refused = false;
    if (!sourceAcquire(src, bytes, "CmiPut", t.rkey, &reg, &mr, &refused))
      return CMI_REGION_EUNSUPPORTED;
    if (refused) {
      staged = true;
      checkPutMessageBytes(bytes);
    }
  }
  CmiAttachRec *rec = beginRemote(a, "CmiPut");
  counted(a);
  qdIssued(t, true, local);
  if (bytes == 0) {
    putRemote(a, rec, offset, src, 0, local);
    return CMI_REGION_OK;
  }
  showPath(staged ? kPathPutDeviceStaged : kPathPutDeviceSignal, bytes, t);
  a->inFlight.fetch_add(1, std::memory_order_relaxed);
  DeviceCopy c{};
  c.local = local;
  c.handle = a;
  c.rec = rec;
  c.put = true;
  c.kind = staged ? kStagedPut : kNetPut;
  if (staged) {
    void *bounce = stagingAcquire(bytes, "CmiPut");
    c.net = new PutCtx{rec, local, a, nullptr, mr, bounce, bytes, offset};
    deviceIssue(bounce, src, bytes, stream, c);
  } else {
    c.net = new PutCtx{rec, local, a, reg, mr, src, bytes, offset};
    deviceIssue(nullptr, nullptr, 0, stream, c);
  }
  return CMI_REGION_OK;
}

// A device get from another process through the network: counted as
// CmiGet's RMA get is (created at the call, processed at its completion),
// plus the batch entry, and deferred on stream as putDeviceNetwork defers a
// put, so that the read starts after the work queued there. Staged: the
// batch's completion sends the get request, and a reply into device memory
// is copied in on the runtime stream (getReplyHandler). A 0-byte get
// completes at the call, as a host one does. CMI_REGION_EUNSUPPORTED, with
// nothing done, for device memory as dst whose allocation cannot be found;
// staged for one whose registration the network refused.
int getDeviceNetwork(void *dst, size_t bytes, CmiAttachmentRec *a,
                     size_t offset, CmiCounter local, void *stream,
                     bool staged) {
  const CmiTarget &t = a->target;
  checkLocalState(a, "CmiGet");
  if (bytes == 0) {
    qdIssued(t, false, local);
    if (local != nullptr) contributeLocal(local, "CmiGet");
    return CMI_REGION_OK;
  }
  comm_backend::mr_t mr = comm_backend::MR_NULL;
  SourceReg *reg = nullptr;
  bool refused = false;
  if (!staged &&
      !sourceAcquire(dst, bytes, "CmiGet", t.rkey, &reg, &mr, &refused))
    return CMI_REGION_EUNSUPPORTED;
  if (refused) staged = true;
  if (staged) checkGetMessageBytes(bytes);
  CmiAttachRec *rec = beginRemote(a, "CmiGet");
  showPath(staged ? kPathGetDeviceStaged : kPathGetDeviceRdma, bytes, t);
  qdCount(1, 0); // the get
  qdIssued(t, false, local);
  a->inFlight.fetch_add(1, std::memory_order_relaxed);
  DeviceCopy c{};
  c.local = local;
  c.handle = a;
  c.rec = rec;
  c.put = false;
  c.kind = staged ? kStagedGet : kNetGet;
  const CmiDeviceOps *ops = deviceOps();
  uint32_t flushBits = 0;
  int d = staged || (local != nullptr && ops->flushRemoteWrites != nullptr)
              ? ops->pointerDevice(dst)
              : CMI_DEVICE_NONE;
  if (!staged && d >= 0) flushBits = devBit(d);
  auto *ctx = new GetCtx{rec, local, dst, a, reg, mr, t.pieceAddr + offset,
                         bytes, flushBits};
  ctx->stageDst = staged && d >= 0;
  ctx->dstDev = d;
  c.net = ctx;
  deviceIssue(nullptr, nullptr, 0, stream, c);
  return CMI_REGION_OK;
}

// The get request of a get without one-sided support (CmiGet's host path,
// and a staged device get); the reply ends it (getReplyHandler).
void sendGetRequest(const CmiTarget &t, GetCtx *ctx) {
  auto *m = static_cast<GetRequestMsg *>(CmiAlloc(sizeof(GetRequestMsg)));
  m->src = ctx->src;
  m->bytes = ctx->bytes;
  m->regionSlot = t.regionSlot;
  m->regionGen = t.regionGen;
  m->replyPe = CmiMyPe();
  m->ctx = ctx;
  CmiSetHandler(m, CpvAccess(regionGetRequestHandlerIdx));
  CmiSyncSendAndFree(t.ownerPe, sizeof(GetRequestMsg), m);
}

#if CMI_REGION_CHECKS
// The host paths' memory (design 8, Q65): device memory there needs a
// device put or get.
void checkHostPointer(const void *p, size_t bytes, const char *call,
                      const char *what) {
  const CmiDeviceOps *ops = deviceOps();
  if (ops == nullptr || bytes == 0) return;
  int dev = ops->pointerDevice(p);
  if (dev >= 0)
    CmiAbort("%s: %s %p is memory of device %d; with a host region, device "
             "memory needs a stream\n", call, what, p, dev);
}
#endif

// Whether a host peer reaches the target's piece through shared memory: the
// piece and the region's slot mapped.
bool sameHostData(const CmiAttachmentRec *a) {
  return a->peerData != kDataNetwork && a->peerSlot != nullptr;
}

// Whether a host peer's put goes through shared memory: the piece, the
// region's slot and the counter, if the target has one, all mapped. An
// xpmem attachment the owner's detach request removed is not used: the
// put aborts in beginRemote.
bool sameHostPut(const CmiAttachmentRec *a) {
  return sameHostData(a) &&
         (!(a->target.flags & kTargetHasCounter) || a->peerLine != nullptr);
}

// Whether a host peer's device put or get (a device region, or a stream)
// goes through shared memory: only a device region, through the
// registration's IPC mapping (attachDevice set it only with the region's
// slot and the counter's line mapped). A host region with a stream from a
// host peer returns CMI_REGION_EUNSUPPORTED.
bool sameHostDevice(const CmiAttachmentRec *a) {
  return a->peerData == kDataDeviceIpc;
}

} // namespace

CMI_WARN_UNUSED_RESULT int CmiPut(CmiAttachment a, size_t offset,
                                  const void *src, size_t bytes,
                                  const CmiLayout *srcLayout, CmiCounter local,
                                  void *stream) {
  checkHandle(a, "CmiPut");
  const CmiTarget &tg = a->target;
  if (!(tg.flags & kTargetHasRegion)) return CMI_REGION_ENOREGION;
  bool device = tg.memKind == CMI_MEM_DEVICE || stream != nullptr;
  bool peer = device && !isLocal(tg);
  // another process without the IPC path: the network, or staged through
  // host memory, for a device region
  bool net = peer && !sameHostDevice(a);
  DeviceVia via = net ? deviceVia(tg) : kViaNone;
  if (srcLayout != nullptr || (net && via == kViaNone))
    return CMI_REGION_EUNSUPPORTED;
  if (offset > tg.pieceBytes || bytes > tg.pieceBytes - offset)
    return CMI_REGION_ECAPACITY;
  if (net)
    return putDeviceNetwork(a, offset, src, bytes, local, stream,
                            via == kViaStaged);
  if (device) {
    char *dst = peer ? a->peerPiece : (char *)(uintptr_t)tg.pieceAddr;
    deviceTransfer(a, dst + offset, src, bytes, true, local, stream, "CmiPut",
                   peer);
    return CMI_REGION_OK;
  }
#if CMI_REGION_CHECKS
  checkHostPointer(src, bytes, "CmiPut", "src");
#endif
  bool hasCounter = (tg.flags & kTargetHasCounter) != 0;
  if (!isLocal(tg) && sameHostPut(a)) {
    putSameHost(a, offset, src, bytes, local);
    return CMI_REGION_OK;
  }
  if (!isLocal(tg)) {
    CmiAttachRec *rec = beginRemote(a, "CmiPut");
    counted(a);
    qdIssued(tg, true, local);
    putRemote(a, rec, offset, src, bytes, local);
    return CMI_REGION_OK;
  }
  checkLocalState(a, "CmiPut");
  liveRegionHere(tg, "CmiPut");
  CounterLine *L = hasCounter ? liveLine(a, counted(a), "CmiPut") : nullptr;
  qdIssued(tg, hasCounter, local);
  memcpy((char *)(uintptr_t)tg.pieceAddr + offset, src, bytes);
  if (L != nullptr) contribute(L, 1, "CmiPut");
  if (local != nullptr) contributeLocal(local, "CmiPut");
  return CMI_REGION_OK;
}

CMI_WARN_UNUSED_RESULT int CmiGet(void *dst, size_t bytes,
                                  const CmiLayout *dstLayout, CmiAttachment a,
                                  size_t offset, CmiCounter local,
                                  void *stream) {
  checkHandle(a, "CmiGet");
  const CmiTarget &tg = a->target;
  if (!(tg.flags & kTargetHasRegion)) return CMI_REGION_ENOREGION;
  bool device = tg.memKind == CMI_MEM_DEVICE || stream != nullptr;
  bool peer = device && !isLocal(tg);
  bool net = peer && !sameHostDevice(a); // as in CmiPut
  DeviceVia via = net ? deviceVia(tg) : kViaNone;
  if (dstLayout != nullptr || (net && via == kViaNone))
    return CMI_REGION_EUNSUPPORTED;
  if (offset > tg.pieceBytes || bytes > tg.pieceBytes - offset)
    return CMI_REGION_ECAPACITY;
  if (net)
    return getDeviceNetwork(dst, bytes, a, offset, local, stream,
                            via == kViaStaged);
  if (device) {
    const char *src = peer ? a->peerPiece : (const char *)(uintptr_t)tg.pieceAddr;
    deviceTransfer(a, dst, src + offset, bytes, false, local, stream, "CmiGet",
                   peer);
    return CMI_REGION_OK;
  }
#if CMI_REGION_CHECKS
  checkHostPointer(dst, bytes, "CmiGet", "dst");
#endif
  if (isLocal(tg)) {
    checkLocalState(a, "CmiGet");
    liveRegionHere(tg, "CmiGet");
    memcpy(dst, (const char *)(uintptr_t)tg.pieceAddr + offset, bytes);
    qdIssued(tg, false, local);
    if (local != nullptr) contributeLocal(local, "CmiGet");
    return CMI_REGION_OK;
  }
  if (sameHostData(a)) {
    // a host peer: one copy from the piece through its mapping, complete
    // when it returns; checked and in flight as a put through shared memory
    // is (putSameHost)
    CmiAttachRec *rec = beginRemote(a, "CmiGet");
    showPath(a->peerData == kDataXpmem ? kPathGetXpmem : kPathGetArena, bytes,
             tg);
    checkRegionSlot(a->peerSlot, tg, "CmiGet");
    memcpy(dst, a->peerPiece + offset, bytes);
    operationDone(rec);
    qdIssued(tg, false, local);
    if (local != nullptr) contributeLocal(local, "CmiGet");
    return CMI_REGION_OK;
  }
  if (bytes == 0) {
    // nothing to read: complete now, as within a process
    checkLocalState(a, "CmiGet");
    qdIssued(tg, false, local);
    if (local != nullptr) contributeLocal(local, "CmiGet");
    return CMI_REGION_OK;
  }
  bool rma = g_useRma && (tg.flags & kTargetHasRkey);
  if (!rma) checkGetMessageBytes(bytes);
  CmiAttachRec *rec = beginRemote(a, "CmiGet");
  // created here, processed at its completion (design 4.8)
  qdCount(1, 0);
  qdIssued(tg, false, local);
  // in flight through this handle until the data is in dst (getDone)
  a->inFlight.fetch_add(1, std::memory_order_relaxed);
  auto *ctx = new GetCtx{rec, local, dst, a};
  if (rma) {
    comm_backend::issueRget(CmiNodeToGlobal(tg.ownerNode), dst, bytes,
                            comm_backend::MR_NULL,
                            (void *)(uintptr_t)(tg.pieceAddr + offset),
                            const_cast<uint8_t *>(tg.rkey), getLocalDone, ctx);
    return CMI_REGION_OK;
  }
  ctx->src = tg.pieceAddr + offset;
  ctx->bytes = bytes;
  sendGetRequest(tg, ctx);
  return CMI_REGION_OK;
}

CMI_WARN_UNUSED_RESULT int CmiSignal(CmiAttachment a) {
  checkHandle(a, "CmiSignal");
  const CmiTarget &tg = a->target;
  if (!(tg.flags & kTargetHasCounter)) return CMI_REGION_ENOCOUNTER;
  if (!isLocal(tg) && a->peerLine != nullptr) {
    // a host peer: the decrement through the owner's area (design 5.2 (b)),
    // in flight from beginRemote to operationDone, as any transfer to
    // another process is, so that the owner's detach request either waits
    // for it or makes it abort
    CmiAttachRec *rec = beginRemote(a, "CmiSignal");
    showPath(kPathSignalShared, 0, tg);
    CounterLine *L = checkLine(a->peerLine, tg, counted(a), "CmiSignal");
    qdIssued(tg, true, nullptr, true);
    contributePeer(L, a->peerFired, tg, "CmiSignal");
    operationDone(rec);
    return CMI_REGION_OK;
  }
  if (!isLocal(tg)) {
    CmiAttachRec *rec = beginRemote(a, "CmiSignal");
    showPath(kPathSignalMessage, 0, tg);
    counted(a);
    qdIssued(tg, true, nullptr);
    auto *m = static_cast<SignalMsg *>(CmiAlloc(sizeof(SignalMsg)));
    m->rank = CmiRankOf(tg.ownerPe);
    m->index = tg.counterIndex;
    m->gen = tg.counterGen;
    reinterpret_cast<CmiMessageHeader *>(m)->messageSize = sizeof(SignalMsg);
    if (g_signalAm >= 0) {
#if CMK_SHRINK_EXPAND
      CmiRescaleCountAmSent();
#endif
      comm_backend::issueAm(CmiNodeToGlobal(tg.ownerNode), m,
                            sizeof(SignalMsg), MRFIELD(m), CommLocalHandler,
                            g_signalAm, nullptr);
    } else {
      CmiSetHandler(m, CpvAccess(regionSignalMsgHandlerIdx));
      CmiSyncSendAndFree(tg.ownerPe, sizeof(SignalMsg), m);
    }
    operationDone(rec);
    return CMI_REGION_OK;
  }
  checkLocalState(a, "CmiSignal");
  CounterLine *L = liveLine(a, counted(a), "CmiSignal");
  qdIssued(tg, true, nullptr);
  contribute(L, 1, "CmiSignal");
  return CMI_REGION_OK;
}

// The transfers through a that complete after their call returns, and have
// not yet (design 10.3: an origin object waits for them before it
// migrates). The count is the handle's, not its registration's.
int CmiAttachmentInFlight(CmiAttachment a) {
  checkHandle(a, "CmiAttachmentInFlight");
  return a->inFlight.load(std::memory_order_acquire);
}

// The owner PE's counters that host peers completed (design 5.3): takes the
// PE's whole fired list in one exchange, and queues each line's message, as
// a firing within the process does. Called from CmiSchedulerPollIpc when
// the list is not empty. Each index's message is PeState::messages[index],
// never freed, and its handler (fireHandler) makes the same checks as for a
// firing within the process: a message whose counter was destroyed in the
// meantime gives its withheld index back (completeCounter), and one whose
// counter's destroy was called but has not completed consumes the round and
// runs no action.
int CmiRegionTakeFired(void) {
  PeState *ps = peState();
  std::atomic<uint32_t> *head = firedHeadOf(ps->rank);
  if (head == nullptr) return 0;
#if CMI_REGION_CHECKS
  // +region_test_take_delay: the list stays untaken that long from when this
  // PE first finds it not empty, while the scheduler handles everything else
  if (g_takeDelayMs > 0) {
    if (head->load(std::memory_order_relaxed) == 0) return 0;
    double now = CmiWallTimer();
    if (ps->takeHeldSince < 0) ps->takeHeldSince = now;
    if (now - ps->takeHeldSince < g_takeDelayMs * 1e-3) return 0;
    ps->takeHeldSince = -1;
  }
#endif
  uint32_t v = head->exchange(0, std::memory_order_acquire);
  int n = 0;
  // the whole list is read before any of its messages can run, so no line
  // on it is pushed again meanwhile
  while (v != 0) {
    uint32_t index = v - 1;
    CounterLine *L = lineOf(ps->rank, index);
    if (L == nullptr)
      CmiAbort("regions: PE %d's fired list names counter %u, which never "
               "existed\n", CmiMyPe(), index);
    v = L->firedNext.load(std::memory_order_relaxed);
    FireMsg *m = index < ps->messages.size() ? ps->messages[index] : nullptr;
    if (m != nullptr) {
      CmiPushPE(ps->rank, m);
      n++;
    }
  }
  return n;
}

// A device batch's entry other than a copy within the process or through
// IPC: its stream's work has completed.
void cmi_region::deviceEntryDone(const DeviceCopy &c) {
  switch (c.kind) {
  case kNetPut: {
    const CmiTarget &t = c.handle->target;
    auto *ctx = static_cast<PutCtx *>(c.net);
    comm_backend::issueRputSignal(
        CmiNodeToGlobal(t.ownerNode), ctx->src, ctx->bytes, ctx->mr,
        (uintptr_t)(t.pieceDisp + ctx->offset), const_cast<uint8_t *>(t.rkey),
        CmiRankOf(t.ownerPe), g_putKinds[t.sigKind], t.sigValue, putLocalDone,
        ctx);
    return;
  }
  case kNetGet: {
    const CmiTarget &t = c.handle->target;
    auto *ctx = static_cast<GetCtx *>(c.net);
    comm_backend::issueRget(CmiNodeToGlobal(t.ownerNode), ctx->dst,
                            ctx->bytes, ctx->mr, (void *)(uintptr_t)ctx->src,
                            const_cast<uint8_t *>(t.rkey), getLocalDone, ctx);
    return;
  }
  case kStagedPut: { // the pinned buffer holds src
    auto *ctx = static_cast<PutCtx *>(c.net);
    void *bounce = const_cast<void *>(ctx->src);
    sendPutMessage(c.handle->target, ctx->offset, bounce, ctx->bytes);
    stagingRelease(bounce, ctx->bytes);
    putDone(ctx);
    return;
  }
  case kStagedGet:
    sendGetRequest(c.handle->target, static_cast<GetCtx *>(c.net));
    return;
  case kStagedArrival: { // the owner's copy into its region
    auto *s = static_cast<StagedOwner *>(c.net);
    // the destroy waits for the copy, unless the counter it waited on was
    // moved before the put landed (CmiCounterMove)
    PeState *ps = peState();
    if (s->regionSlot >= ps->regions.size() ||
        ps->regions[s->regionSlot] == nullptr ||
        ps->regions[s->regionSlot]->generation != s->regionGen)
      CmiAbort("CmiPut: a put from PE %d staged through host memory was "
               "copied into region slot %u (generation %u) of PE %d after "
               "the region's destroy had completed. A counter moved "
               "(CmiCounterMove) before every contribution to it had landed "
               "lets the destroy complete; move it once CmiCounterLanded "
               "shows them all\n",
               s->pe, s->regionSlot, s->regionGen, CmiMyPe());
    stagingRelease(s->bounce, s->bytes);
    putLanded(s->flags, s->counterIndex, s->counterGen, s->regionSlot);
    delete s;
    return;
  }
  case kStagedReply: { // the owner's copy out of its region
    auto *s = static_cast<StagedOwner *>(c.net);
    sendGetReply(s->pe, static_cast<GetCtx *>(s->reply), s->bounce, s->bytes);
    stagingRelease(s->bounce, s->bytes);
    delete s;
    return;
  }
  case kStagedGetDone: { // the reader's copy into dst
    auto *ctx = static_cast<GetCtx *>(c.net);
    stagingRelease(ctx->bounce, ctx->bytes);
    getDone(ctx);
    return;
  }
  case kNotify: // a copy of the layer above
    c.notify(c.net);
    return;
  default:
    CmiAbort("regions: a device batch entry of unknown kind %d\n", (int)c.kind);
  }
}

DeviceVia cmi_region::deviceVia(const CmiTarget &t, const char **why) {
  const char *w = nullptr;
  DeviceVia v = kViaNone;
  const CmiDeviceOps *ops = deviceOps();
  if (t.memKind != CMI_MEM_DEVICE) {
    w = "the region is host memory";
  } else if (ops == nullptr) {
    w = "this process has no device operations (CmiRegionSetDeviceOps)";
  } else if (!g_usePutSignal) { // false also without one-sided transfers
    w = !g_useRma ? "the network has no one-sided transfers"
                  : "the network has no put with signal";
    v = kViaStaged;
  } else if (!(t.flags & kTargetHasRkey)) {
    // with put with signal every device region is registered when there is
    // another process (CmiRegionCreate), unless the network refused it
    w = "the network refused to register the owner's device memory";
    v = kViaStaged;
  } else if (ops->allocationBase == nullptr || ops->allocationId == nullptr) {
    w = "this process's device operations have no allocationBase or "
        "allocationId, which register device memory with the network";
  } else {
    v = kViaNetwork;
  }
  if (why != nullptr) *why = w;
  return v;
}
