// Neighborhood-averaging seed balancer over a C-regular random graph.
//
//  - Every PE is a vertex of a C-regular random graph. The graph is generated
//    from a fixed seed, so each PE computes the same one and keeps its own row.
//  - A message enqueued with CLD_ANYWHERE (a seed) waits in the deque of the
//    PE that created it. The PE runs the newest seed first, which walks a
//    divide-and-conquer tree depth first, and exports the oldest ones, which
//    are the largest subtrees.
//  - A PE whose load (deque length) is above the average of itself and its
//    neighbors sends each neighbor below the average its deficit, as one
//    message holding a batch of seeds.
//  - A PE learns its neighbors' loads from the batches and from status
//    messages. A status is sent when the load has changed by +cldStatusDelta
//    since the last value sent to that neighbor, or has become 0, and not
//    sooner than +cldStatusInterval after it.
//
// Only the owner touches its deque: seeds from a neighbor arrive as an
// ordinary message whose handler runs on this PE. There are no locks.
//
// The schedulers call CldTakeSeed (cldb.h), which checks the balance and then
// returns the newest seed. No priorities yet: seeds are taken in deque order
// whatever their priority.
//
// Options: see parseOptions. Design notes: doc/internals/seed-balancing.md.

#include "cldb.h"
#include "cldb_regular_graph.h"
#include "converse_internal.h"
#include <cstring>
#include <deque>
#include <vector>

void LoadNotifyFn(int) {}

const char *CldGetStrategy() { return "neighborhood"; }

// ---------------------------------------------------------------------------
// Per-PE state (one scheduler thread per PE)
// ---------------------------------------------------------------------------

static thread_local std::deque<char *> seedDeque; // top = back, bottom = front
static thread_local std::vector<int> nbrs;        // neighbor PE ids
static thread_local std::vector<int> nbrLoad;     // last known load per nbr
static thread_local std::vector<int> lastSent;    // last load sent per nbr

static thread_local std::vector<double> lastSentTime; // only with an interval
static thread_local int nextNbr = 0; // where the next export round starts
// Something changed since the last balance check: the deque, a neighbor's load,
// or a status is being held back. An idle PE calls CldTakeSeed many times per
// scheduler iteration, and without a change the check has nothing to do.
static thread_local bool balanceDue = false;
static thread_local int takesSinceCheck = 0;

static thread_local int CldSeedBatchHandlerIndex;
static thread_local int CldStatusHandlerIndex;

// knobs (same values on every PE; parsed from the command line)
static thread_local int cldC = 6;
static thread_local int statusDelta = 2;
static thread_local double statusInterval = 0.0; // seconds
static thread_local int batchMax = 64;
static thread_local int seedWeight = 8;
static thread_local int balancePeriod = 1;
static thread_local bool seedStats = false;

// stats
static thread_local long statSeedsLocal = 0;    // seeds enqueued by this PE
static thread_local long statSeedsExecuted = 0; // seeds run on this PE
static thread_local long statSeedsImported = 0;
static thread_local long statSeedsExported = 0;
static thread_local long statBatches = 0;
static thread_local long statStatusMsgs = 0;
static thread_local size_t statMaxLoad = 0; // longest deque

static constexpr uint64_t GRAPH_SEED = 0x5EEDBA1AULL;

// ---------------------------------------------------------------------------
// Message formats
// ---------------------------------------------------------------------------

struct StatusMsg {
  char core[CmiMsgHeaderSizeBytes];
  int srcPe;
  int load;
};

// Batch layout (zero-copy delivery): after the BatchHeader, each seed record
// is [CmiChunkHeader][seed bytes], aligned to ALIGN_BYTES. The embedded
// chunk header's ref field holds a NEGATIVE byte offset back to the batch
// allocation's own header — CmiFree/CmiAllocFindEnclosing interpret that as
// "sub-message of an enclosing block" and decrement the batch's refcount
// instead. The receiver therefore pushes INTERIOR POINTERS straight into its
// deque (no per-seed alloc or copy); the batch block is freed automatically
// when its last seed is executed (charm frees it) or re-exported.
// Offsets are relative, so they survive the byte-copy across the wire.
struct BatchHeader {
  char core[CmiMsgHeaderSizeBytes];
  int srcPe;
  int srcLoad; // sender's load AFTER this export (piggybacked status)
  int count;
};

#define CLD_ALIGN_CHUNK(x) (((x) + (ALIGN_BYTES - 1)) & ~(ALIGN_BYTES - 1))

// ---------------------------------------------------------------------------
// Load bookkeeping helpers
// ---------------------------------------------------------------------------

static inline int myLoad() { return static_cast<int>(seedDeque.size()); }

static int nbrIndexOf(int pe) {
  for (size_t i = 0; i < nbrs.size(); ++i)
    if (nbrs[i] == pe)
      return static_cast<int>(i);
  return -1;
}

// A seed from a neighbor goes to the bottom, so the PE first finishes the
// subtree it is in. On top, each import would leave one more unfinished subtree
// waiting below it, and the deque would grow with the number of imports.
static thread_local bool importTop = false; // +cldImportTop

static void pushSeed(char *msg, bool top) {
  if (top)
    seedDeque.push_back(msg);
  else
    seedDeque.push_front(msg);
  if (seedDeque.size() > statMaxLoad)
    statMaxLoad = seedDeque.size();
  balanceDue = true;
}

// Neighbor i was just told this load, in a status or a batch.
static void recordSent(int i, int load) {
  lastSent[i] = load;
  if (statusInterval > 0)
    lastSentTime[i] = CmiWallTimer();
}

static void sendStatusIfStale(int i, int load) {
  if (load == lastSent[i])
    return;
  // Becoming empty is always worth telling: a neighbor that believes this PE
  // still has a seed counts it in the average and may send nothing.
  if (load != 0 && std::abs(load - lastSent[i]) < statusDelta)
    return;
  if (statusInterval > 0 && CmiWallTimer() - lastSentTime[i] < statusInterval) {
    balanceDue = true; // look again, although nothing else may change
    return;
  }
  StatusMsg *m = (StatusMsg *)CmiAlloc(sizeof(StatusMsg));
  m->srcPe = CmiMyPe();
  m->load = load;
  CmiSetHandler(m, CldStatusHandlerIndex);
  CmiSyncSendAndFree(nbrs[i], sizeof(StatusMsg), (char *)m);
  recordSent(i, load);
  ++statStatusMsgs;
}

// ---------------------------------------------------------------------------
// Export path: peel seeds off the BOTTOM, pack into one message per neighbor
// ---------------------------------------------------------------------------

// Diagnostic path (+cldNoBatch): ship each seed as its own message through
// the classic CldSwitchHandler route — no copy, no batching. Dest executes
// via its Csd queue rather than its deque.
static thread_local bool noBatch = false;

static void exportSingles(int nbrIdx, int want) {
  int destPe = nbrs[nbrIdx];
  int sent = 0;
  while (sent < want && !seedDeque.empty()) {
    char *msg = seedDeque.front();
    seedDeque.pop_front();
    int len, queueing, priobits;
    unsigned int *prioptr;
    CldPackFn pfn;
    CldInfoFn ifn = (CldInfoFn)CmiHandlerToFunction(CmiGetInfo(msg));
    ifn(msg, &pfn, &len, &queueing, &priobits, &prioptr);
    if (pfn && CmiNodeOf(destPe) != CmiMyNode()) {
      pfn((void **)&msg);
      ifn(msg, &pfn, &len, &queueing, &priobits, &prioptr);
    }
    CldSwitchHandler(msg, CpvAccess(CldHandlerIndex));
    CmiSyncSendAndFree(destPe, len, msg);
    ++sent;
  }
  statSeedsExported += sent;
  CldRelocatedMessages += sent;
  nbrLoad[nbrIdx] += sent;
  recordSent(nbrIdx, myLoad());
}

static void exportBatch(int nbrIdx, int want) {
  if (noBatch) {
    exportSingles(nbrIdx, want);
    return;
  }
  int destPe = nbrs[nbrIdx];
  int count = 0;
  int totalBytes = CLD_ALIGN_CHUNK(sizeof(BatchHeader));

  // First pass: gather up to `want` seeds (bottom-first) and their lengths.
  std::vector<char *> picked;
  std::vector<int> lens;
  picked.reserve(want);
  while (count < want && !seedDeque.empty()) {
    char *msg = seedDeque.front();
    seedDeque.pop_front();
    int len, queueing, priobits;
    unsigned int *prioptr;
    CldPackFn pfn;
    CldInfoFn ifn = (CldInfoFn)CmiHandlerToFunction(CmiGetInfo(msg));
    ifn(msg, &pfn, &len, &queueing, &priobits, &prioptr);
    // Pack UNCONDITIONALLY before serializing into the batch: an unpacked
    // envelope is not a self-contained byte string (it may carry live
    // pointers), and unlike CmiSyncSendAndFree-of-the-original, a memcpy'd
    // copy plus CmiFree of the original leaves those dangling. The charm
    // handler unpacks on delivery (isPacked check), same as network arrival.
    if (pfn) {
      pfn((void **)&msg);
      ifn(msg, &pfn, &len, &queueing, &priobits, &prioptr);
    }
    picked.push_back(msg);
    lens.push_back(len);
    totalBytes += sizeof(CmiChunkHeader) + CLD_ALIGN_CHUNK(len);
    ++count;
  }
  if (count == 0)
    return;

  BatchHeader *batch = (BatchHeader *)CmiAlloc(totalBytes);
  batch->srcPe = CmiMyPe();
  batch->srcLoad = myLoad();
  batch->count = count;
  // Each record: an embedded CmiChunkHeader whose ref = -(byte offset from
  // this embedded header back to the batch allocation's header), followed by
  // the seed bytes. `batch` points just past the batch's own CmiChunkHeader.
  char *p = (char *)batch + CLD_ALIGN_CHUNK(sizeof(BatchHeader));
  for (int k = 0; k < count; ++k) {
    CmiChunkHeader *h = (CmiChunkHeader *)p;
    h->size = lens[k];
    h->mr = nullptr;
    h->setRef(-(int)((char *)h -
                     ((char *)batch - sizeof(CmiChunkHeader))));
    std::memcpy(p + sizeof(CmiChunkHeader), picked[k], lens[k]);
    CmiFree(picked[k]);
    p += sizeof(CmiChunkHeader) + CLD_ALIGN_CHUNK(lens[k]);
  }
  CmiSetHandler(batch, CldSeedBatchHandlerIndex);
  CmiSyncSendAndFree(destPe, totalBytes, (char *)batch);

  statSeedsExported += count;
  ++statBatches;
  CldRelocatedMessages += count;
  // Optimistic bookkeeping so the next balance round doesn't double-send
  // before the neighbor's own status arrives.
  nbrLoad[nbrIdx] += count;
  recordSent(nbrIdx, myLoad()); // srcLoad piggybacked above
}

// Neighborhood averaging (Saletore, DMCC'90, Fig. 3): if this PE is above the
// average of itself and its neighbors, raise each neighbor below the average
// toward it. The average is rounded up: rounded down, a PE with fewer seeds
// than |nbrs|+1 and idle neighbors computed 0 and sent nothing. Rounded up, the
// sender keeps at least the average and no neighbor is raised above it, so
// seeds are not sent back and forth.
static void balance() {
  balanceDue = false;
  takesSinceCheck = 0;
  int n = static_cast<int>(nbrs.size());
  if (n == 0)
    return;

  long sum = myLoad();
  for (int i = 0; i < n; ++i)
    sum += nbrLoad[i];
  int avg = static_cast<int>((sum + n) / (n + 1));

  if (myLoad() <= avg) {
    for (int i = 0; i < n; ++i)
      sendStatusIfStale(i, myLoad());
    return;
  }

  // Start at another neighbor each time: a small surplus reaches only the
  // first ones.
  int first = nextNbr;
  nextNbr = (nextNbr + 1) % n;
  for (int k = 0; k < n && myLoad() > avg; ++k) {
    int i = (first + k) % n;
    if (nbrLoad[i] >= avg)
      continue;
    exportBatch(i, std::min({avg - nbrLoad[i], myLoad() - avg, batchMax}));
  }
}

// ---------------------------------------------------------------------------
// Scheduler interface (cldb.h)
// ---------------------------------------------------------------------------

// The balance check comes before the take, so a PE that is about to run a long
// seed first sends away what its neighbors lack.
void *CldTakeSeed() {
  if (balanceDue && (seedDeque.empty() || ++takesSinceCheck >= balancePeriod))
    balance();
  if (seedDeque.empty())
    return nullptr;
  char *msg = seedDeque.back();
  seedDeque.pop_back();
  balanceDue = true;
  ++statSeedsExecuted;
  return msg;
}

int CldSeedPollWeight() { return seedWeight; }

// ---------------------------------------------------------------------------
// Message handlers
// ---------------------------------------------------------------------------

static void CldStatusHandler(void *vmsg) {
  StatusMsg *m = static_cast<StatusMsg *>(vmsg);
  int i = nbrIndexOf(m->srcPe);
  if (i >= 0)
    nbrLoad[i] = m->load;
  balanceDue = true;
  CmiFree(m);
}

// Delivery policy, decided at the RECEIVER per batch:
//  - same-node batches: zero-copy (the block handed over is the sender's own
//    allocation; nothing is pinned).
//  - cross-node batches: copy each seed out and free the batch immediately —
//    zero-copy there pins the transport's receive buffer until the last seed
//    is consumed, which starves the pool (measured: ~15% slowdown, laptop).
// Overrides for experiments: +cldCopyAtDest forces copying everywhere;
// +cldZCRemote forces zero-copy everywhere.
static thread_local bool copyAtDest = false;
static thread_local bool zcRemote = false;

static void CldSeedBatchHandler(void *vmsg) {
  BatchHeader *batch = static_cast<BatchHeader *>(vmsg);
  int i = nbrIndexOf(batch->srcPe);
  if (i >= 0)
    nbrLoad[i] = batch->srcLoad;
  char *p = (char *)batch + CLD_ALIGN_CHUNK(sizeof(BatchHeader));
  bool doCopy =
      copyAtDest ||
      (!zcRemote && CmiNodeOf(batch->srcPe) != CmiMyNode());
  if (doCopy) {
    for (int k = 0; k < batch->count; ++k) {
      CmiChunkHeader *h = (CmiChunkHeader *)p;
      char *seed = (char *)CmiAlloc(h->size);
      std::memcpy(seed, p + sizeof(CmiChunkHeader), h->size);
      pushSeed(seed, importTop);
      p += sizeof(CmiChunkHeader) + CLD_ALIGN_CHUNK(h->size);
    }
    statSeedsImported += batch->count;
    CmiFree(batch);
    return;
  }
  // Zero-copy: hand the interior seed pointers to the deque. Ownership of
  // the batch block transfers to the seeds — each seed's eventual CmiFree
  // walks its embedded header's negative ref to the batch header and
  // decrements it; the block dies with its last seed. We hold `count`
  // owners total: the handler's own reference is inherited by the first
  // seed, and count-1 more are added here. This handler must NOT free.
  for (int k = 1; k < batch->count; ++k)
    CmiReference(batch);
  for (int k = 0; k < batch->count; ++k) {
    CmiChunkHeader *h = (CmiChunkHeader *)p;
    char *seed = p + sizeof(CmiChunkHeader);
    pushSeed(seed, importTop);
    p += sizeof(CmiChunkHeader) + CLD_ALIGN_CHUNK(h->size);
  }
  statSeedsImported += batch->count;
}

// Handlers for explicit-destination messages (same roles as in cldb.rand).
static void CldHandler(void *msg) {
  int len, queueing, priobits;
  unsigned int *prioptr;
  CldInfoFn ifn;
  CldPackFn pfn;
  CldRestoreHandler(static_cast<char *>(msg));
  ifn = (CldInfoFn)CmiHandlerToFunction(CmiGetInfo(msg));
  ifn(msg, &pfn, &len, &queueing, &priobits, &prioptr);
  CsdEnqueueGeneral(msg, queueing, priobits, prioptr);
}

static void CldNodeHandler(void *msg) {
  int len, queueing, priobits;
  unsigned int *prioptr;
  CldInfoFn ifn;
  CldPackFn pfn;
  CldRestoreHandler(static_cast<char *>(msg));
  ifn = (CldInfoFn)CmiHandlerToFunction(CmiGetInfo(msg));
  ifn(msg, &pfn, &len, &queueing, &priobits, &prioptr);
  CmiGetNodeQueue()->push(msg);
}

// ---------------------------------------------------------------------------
// CldEnqueue family
// ---------------------------------------------------------------------------

void CldEnqueue(int pe, void *msg, int infofn) {
  if (pe == CLD_ANYWHERE) {
    // The whole point: a new seed stays HERE until balancing moves it.
    CmiSetInfo(msg, infofn);
    pushSeed(static_cast<char *>(msg), true);
    ++statSeedsLocal;
    return;
  }
  // Explicit destination: same as the rand strategy.
  int len, queueing, priobits;
  unsigned int *prioptr;
  CldInfoFn ifn = (CldInfoFn)CmiHandlerToFunction(infofn);
  CldPackFn pfn;
  if (pe == CmiMyPe() && !CmiImmIsRunning()) {
    ifn(msg, &pfn, &len, &queueing, &priobits, &prioptr);
    CsdEnqueueGeneral(msg, queueing, priobits, prioptr);
  } else {
    ifn(msg, &pfn, &len, &queueing, &priobits, &prioptr);
    if (pfn && CmiNodeOf(pe) != CmiMyNode()) {
      pfn(&msg);
      ifn(msg, &pfn, &len, &queueing, &priobits, &prioptr);
    }
    CldSwitchHandler((char *)msg, CpvAccess(CldHandlerIndex));
    CmiSetInfo(msg, infofn);
    if (pe == CLD_BROADCAST) {
      CmiSyncBroadcastAndFree(len, msg);
    } else if (pe == CLD_BROADCAST_ALL) {
      CmiSyncBroadcastAllAndFree(len, msg);
    } else {
      CmiSyncSendAndFree(pe, len, msg);
    }
  }
}

void CldNodeEnqueue(int node, void *msg, int infofn) {
  int len, queueing, priobits;
  unsigned int *prioptr;
  CldInfoFn ifn = (CldInfoFn)CmiHandlerToFunction(infofn);
  CldPackFn pfn;
  if (node == CLD_ANYWHERE) {
    // Treat node-anywhere as PE-anywhere: keep it in the local deque.
    CldEnqueue(CLD_ANYWHERE, msg, infofn);
    return;
  }
  if (node == CmiMyNode() && !CmiImmIsRunning()) {
    ifn(msg, &pfn, &len, &queueing, &priobits, &prioptr);
    CsdNodeEnqueueGeneral(msg, queueing, priobits, prioptr);
  } else {
    ifn(msg, &pfn, &len, &queueing, &priobits, &prioptr);
    if (pfn) {
      pfn(&msg);
      ifn(msg, &pfn, &len, &queueing, &priobits, &prioptr);
    }
    CldSwitchHandler((char *)msg, CldNodeHandlerIndex);
    CmiSetInfo(msg, infofn);
    if (node == CLD_BROADCAST) {
      CmiSyncNodeBroadcastAndFree(len, msg);
    } else if (node == CLD_BROADCAST_ALL) {
      CmiSyncNodeBroadcastAllAndFree(len, msg);
    } else
      CmiSyncNodeSendAndFree(node, len, msg);
  }
}

// Group/multicast/within-node variants: same as cldb.rand.
void CldEnqueueGroup(CmiGroup grp, void *msg, int infofn) {
  int len, queueing, priobits;
  unsigned int *prioptr;
  CldInfoFn ifn = (CldInfoFn)CmiHandlerToFunction(infofn);
  CldPackFn pfn;
  ifn(msg, &pfn, &len, &queueing, &priobits, &prioptr);
  if (pfn) {
    pfn(&msg);
    ifn(msg, &pfn, &len, &queueing, &priobits, &prioptr);
  }
  CldSwitchHandler((char *)msg, CpvAccess(CldHandlerIndex));
  CmiSetInfo(msg, infofn);
  CmiSyncMulticastAndFree(grp, len, msg);
}

void CldEnqueueWithinNode(void *msg, int infofn) {
  int len, queueing, priobits;
  unsigned int *prioptr;
  CldPackFn pfn;
  CldInfoFn ifn = (CldInfoFn)CmiHandlerToFunction(infofn);
  ifn(msg, &pfn, &len, &queueing, &priobits, &prioptr);
  if (pfn && !CmiMsgIsNokeep(msg)) {
    pfn(&msg);
    ifn(msg, &pfn, &len, &queueing, &priobits, &prioptr);
  }
  CldSwitchHandler((char *)msg, CpvAccess(CldHandlerIndex));
  CmiSetInfo(msg, infofn);
  CmiWithinNodeBroadcast(len, (char *)msg);
}

void CldEnqueueMulti(int npes, const int *pes, void *msg, int infofn) {
  int len, queueing, priobits;
  unsigned int *prioptr;
  CldInfoFn ifn = (CldInfoFn)CmiHandlerToFunction(infofn);
  CldPackFn pfn;
  ifn(msg, &pfn, &len, &queueing, &priobits, &prioptr);
  if (pfn) {
    pfn(&msg);
    ifn(msg, &pfn, &len, &queueing, &priobits, &prioptr);
  }
  CldSwitchHandler((char *)msg, CpvAccess(CldHandlerIndex));
  CmiSetInfo(msg, infofn);
  CmiSyncListSendAndFree(npes, pes, len, msg);
}

// ---------------------------------------------------------------------------
// Init / exit
// ---------------------------------------------------------------------------

static void parseOptions(char **argv) {
  CmiGetArgIntDesc(argv, "+cldC", &cldC,
                   "seed balancer: neighbors per PE, an even number");
  CmiGetArgIntDesc(argv, "+cldStatusDelta", &statusDelta,
                   "seed balancer: load change that is worth a status message");
  int us = 0;
  CmiGetArgIntDesc(argv, "+cldStatusInterval", &us,
                   "seed balancer: least time between two status messages to "
                   "a neighbor, in microseconds (default 0: no limit)");
  statusInterval = us * 1e-6;
  CmiGetArgIntDesc(argv, "+cldBatchMax", &batchMax,
                   "seed balancer: most seeds in one message");
  CmiGetArgIntDesc(argv, "+cldSeedWeight", &seedWeight,
                   "seed balancer: weight of the seed queue in the scheduler's "
                   "slot table (the PE's message queue has 16)");
  CmiGetArgIntDesc(argv, "+cldBalancePeriod", &balancePeriod,
                   "seed balancer: check the balance once per this many seeds");
  seedStats = CmiGetArgFlagDesc(argv, "+cldSeedStats",
                                "seed balancer: print counts per PE at exit");
  // for experiments
  noBatch = CmiGetArgFlagDesc(argv, "+cldNoBatch",
                              "seed balancer: one message per exported seed");
  copyAtDest = CmiGetArgFlagDesc(argv, "+cldCopyAtDest",
                                 "seed balancer: copy seeds out of every batch");
  zcRemote = CmiGetArgFlagDesc(argv, "+cldZCRemote",
                               "seed balancer: never copy seeds out of a batch");
  importTop = CmiGetArgFlagDesc(argv, "+cldImportTop",
                                "seed balancer: run the seeds a PE was sent "
                                "before its own");
  if (cldC < 2 || cldC % 2 || statusDelta < 1 || us < 0 || batchMax < 1 ||
      seedWeight < 1 || balancePeriod < 1)
    CmiAbort("Seed balancer: +cldC must be even and at least 2, "
             "+cldStatusInterval at least 0, and +cldStatusDelta, "
             "+cldBatchMax, +cldSeedWeight and +cldBalancePeriod at least 1\n");
}

// This PE's row of the graph, for the current number of PEs.
static void findNeighbors() {
  int N = CmiNumPes();
  int me = CmiMyPe();
  nbrs.clear();
  if (N - 1 <= cldC) {
    // Too few PEs for a simple C-regular graph: all the others.
    for (int p = 0; p < N; ++p)
      if (p != me)
        nbrs.push_back(p);
  } else {
    RegularGraph g(N, cldC, GRAPH_SEED);
    nbrs = g.neighbors(me);
  }
  nbrLoad.assign(nbrs.size(), 0);
  lastSent.assign(nbrs.size(), 0);
  lastSentTime.assign(nbrs.size(), 0.0);
  nextNbr = 0;
  balanceDue = true;
}

void CldRescale() { findNeighbors(); }

void CldModuleInit(char **argv) {
  CpvInitialize(int, CldHandlerIndex);
  CpvAccess(CldHandlerIndex) = CmiRegisterHandler((CmiHandler)CldHandler);
  CldNodeHandlerIndex = CmiRegisterHandler((CmiHandler)CldNodeHandler);
  CldSeedBatchHandlerIndex =
      CmiRegisterHandler((CmiHandler)CldSeedBatchHandler);
  CldStatusHandlerIndex = CmiRegisterHandler((CmiHandler)CldStatusHandler);
  CldRelocatedMessages = 0;
  CldLoadBalanceMessages = 0;
  CldMessageChunks = 0;

  parseOptions(argv);
  findNeighbors();
  if (seedStats && CmiMyPe() == 0)
    CmiPrintf("Seed balancer> neighborhood: %d neighbors, statusDelta %d, "
              "statusInterval %g us, batchMax %d, seedWeight %d, "
              "balancePeriod %d\n",
              (int)nbrs.size(), statusDelta, statusInterval * 1e6, batchMax,
              seedWeight, balancePeriod);

  CldModuleGeneralInit(argv);
}

// Called by every PE at the start of ConverseExit. Over all PEs, exported /
// created is the mean number of hops per seed.
void CldCallback() {
  if (seedStats)
    CmiPrintf("Seed balancer> PE %d: created %ld run %ld imported %ld "
              "exported %ld batches %ld status %ld longest %zu left %d\n",
              CmiMyPe(), statSeedsLocal, statSeedsExecuted, statSeedsImported,
              statSeedsExported, statBatches, statStatusMsgs, statMaxLoad,
              myLoad());
}
