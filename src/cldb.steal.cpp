// Work-stealing seed balancer within a process, load exchange between processes.
//
//  - Each PE has a deque of seeds (messages enqueued with CLD_ANYWHERE). It runs
//    the newest first, which walks a divide-and-conquer tree depth first.
//  - A PE with no seeds and no messages of its own steals the oldest seed, the
//    largest subtree, from another PE of its process. A counter chooses whom to
//    try: the other PEs in turn, and one time in 16 the central queue.
//  - The central queue of a process holds seeds that came from other processes.
//  - Processes are the vertices of a random regular graph (+cldC). Every
//    +cldPeriod microseconds one PE of a process tells the neighbors its number
//    of waiting seeds, if it changed, and sends seeds to those below the average.
//    A process in which a PE found nothing to steal asks its neighbors for seeds
//    at once. A PE that has messages does not steal, so messages need not count.
//  - Any PE can do the exchange and handle its messages, since any PE can take
//    seeds from any deque of the process.

#include "cldb.h"
#include "cldb_regular_graph.h"
#include "converse_internal.h"
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <vector>

const char *CldGetStrategy() { return "steal"; }

// ---------------------------------------------------------------------------
// Deque with one owner and many thieves: Chase and Lev (SPAA'05), with the
// memory orders of Le et al. (PPoPP'13).
// ---------------------------------------------------------------------------
class StealDeque {
  struct Ring {
    int64_t size;
    std::unique_ptr<std::atomic<char *>[]> slot;
    explicit Ring(int64_t n) : size(n), slot(new std::atomic<char *>[n]) {}
    char *get(int64_t i) { return slot[i & (size - 1)].load(std::memory_order_relaxed); }
    void put(int64_t i, char *x) { slot[i & (size - 1)].store(x, std::memory_order_relaxed); }
  };
  alignas(128) std::atomic<int64_t> top{0};
  alignas(128) std::atomic<int64_t> bottom{0};
  std::atomic<Ring *> ring;
  // A thief may still read a ring that was replaced, so they are kept.
  std::vector<std::unique_ptr<Ring>> rings;

public:
  StealDeque() {
    rings.emplace_back(new Ring(256));
    ring.store(rings.back().get());
  }
  int size() const {
    int64_t n = bottom.load(std::memory_order_relaxed) - top.load(std::memory_order_relaxed);
    return n > 0 ? static_cast<int>(n) : 0;
  }
  void push(char *x) { // owner
    int64_t b = bottom.load(std::memory_order_relaxed);
    int64_t t = top.load(std::memory_order_acquire);
    Ring *r = ring.load(std::memory_order_relaxed);
    if (b - t > r->size - 1) {
      Ring *bigger = new Ring(2 * r->size);
      for (int64_t i = t; i < b; ++i)
        bigger->put(i, r->get(i));
      rings.emplace_back(bigger);
      ring.store(bigger, std::memory_order_release);
      r = bigger;
    }
    r->put(b, x);
    std::atomic_thread_fence(std::memory_order_release);
    bottom.store(b + 1, std::memory_order_relaxed);
  }
  char *pop() { // owner: the newest
    int64_t b = bottom.load(std::memory_order_relaxed) - 1;
    if (b < top.load(std::memory_order_relaxed))
      return nullptr; // only the owner adds, so it stays empty
    Ring *r = ring.load(std::memory_order_relaxed);
    bottom.store(b, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_seq_cst);
    int64_t t = top.load(std::memory_order_relaxed);
    if (t > b) {
      bottom.store(b + 1, std::memory_order_relaxed);
      return nullptr;
    }
    char *x = r->get(b);
    if (t == b) {
      if (!top.compare_exchange_strong(t, t + 1, std::memory_order_seq_cst,
                                       std::memory_order_relaxed))
        x = nullptr; // a thief was first
      bottom.store(b + 1, std::memory_order_relaxed);
    }
    return x;
  }
  char *steal() { // any PE of the process: the oldest
    int64_t t = top.load(std::memory_order_acquire);
    std::atomic_thread_fence(std::memory_order_seq_cst);
    int64_t b = bottom.load(std::memory_order_acquire);
    if (t >= b)
      return nullptr;
    char *x = ring.load(std::memory_order_acquire)->get(t);
    if (!top.compare_exchange_strong(t, t + 1, std::memory_order_seq_cst,
                                     std::memory_order_relaxed))
      return nullptr;
    return x;
  }
};

// ---------------------------------------------------------------------------
// State of the process
// ---------------------------------------------------------------------------
struct Neighbor {
  int node;
  int load = 0;     // last known
  int lastSent = 0; // of this process's load
  bool hungry = true; // asked, and got nothing since
  unsigned int reported = 0;
};
struct Process {
  std::vector<StealDeque> deques;
  std::mutex centralLock;
  std::deque<char *> central;
  std::atomic<int> centralSize{0};
  std::mutex exchangeLock; // for all that follows
  std::vector<Neighbor> nbrs;
  unsigned int lastNumber = 0;
  int pass = 0;
  size_t next = 0;
  int gather = 0;
  std::atomic<bool> anyHungry{false};
  std::atomic<bool> asked{true}; // the neighbors start with hungry = true
  std::atomic<long> lastTick{0};
  std::atomic<double> lastTry{0};
  explicit Process(int size) : deques(size) {}
};
static Process *proc;
static std::once_flag procOnce;

static thread_local StealDeque *mine;
static thread_local unsigned tries = 0; // steals attempted
static thread_local int victim = 0;
static thread_local int failed = 0; // tries since the last seed

static thread_local int BatchHandlerIndex, LoadHandlerIndex;

static thread_local int cldC = 6;
static thread_local int period = 3000; // us
static thread_local int batchMax = 512;
static thread_local int seedWeight = 8;
static thread_local bool seedStats = false;
static const int BATCH_BYTES = 65536;
static const int CENTRAL_EVERY = 16;    // tries
static const int TRIES_PER_CALL = 8;
static const double HUNGRY_GAP = 20e-6; // least time between two exchanges for a
                                        // process that asked
static thread_local long statCreated = 0, statRun = 0, statImported = 0, statStolen = 0,
                         statRemote = 0, statBatches = 0, statStatus = 0;

struct LoadReport {
  int node, load;
  unsigned int number;
  int pass;
};
struct LoadMsg {
  char core[CmiMsgHeaderSizeBytes];
  LoadReport report;
  bool hungry;
};
struct BatchHeader {
  char core[CmiMsgHeaderSizeBytes];
  LoadReport report;
  int count;
};
static size_t alignUp(size_t x) { return (x + ALIGN_BYTES - 1) & ~(size_t)(ALIGN_BYTES - 1); }
static const size_t BATCH_BODY = alignUp(sizeof(BatchHeader));

static int processLoad() {
  int sum = proc->centralSize.load(std::memory_order_relaxed);
  for (auto &d : proc->deques)
    sum += d.size();
  return sum;
}

static char *takeCentral() {
  if (proc->centralSize.load(std::memory_order_relaxed) == 0)
    return nullptr;
  std::lock_guard<std::mutex> g(proc->centralLock);
  if (proc->central.empty())
    return nullptr;
  char *x = proc->central.front();
  proc->central.pop_front();
  proc->centralSize.fetch_sub(1, std::memory_order_relaxed);
  return x;
}

// ---------------------------------------------------------------------------
// Between processes. The functions here run with exchangeLock held.
// ---------------------------------------------------------------------------
static LoadReport reportTo(Neighbor &n, int load) {
  n.lastSent = load;
  return {CmiMyNode(), load, ++proc->lastNumber, proc->pass};
}
static void sendLoad(Neighbor &n, int load, bool hungry) {
  LoadMsg *m = (LoadMsg *)CmiAlloc(sizeof(LoadMsg));
  m->report = reportTo(n, load);
  m->hungry = hungry;
  CmiSetHandler(m, LoadHandlerIndex);
  CmiSyncNodeSendAndFree(n.node, sizeof(LoadMsg), (char *)m);
  ++statStatus;
}
static Neighbor *applyReport(const LoadReport &r) {
  if (r.pass != proc->pass)
    return nullptr;
  for (auto &n : proc->nbrs)
    if (n.node == r.node) {
      if ((int)(r.number - n.reported) > 0) {
        n.reported = r.number;
        n.load = r.load;
        if (r.load > 0)
          n.hungry = false;
      }
      return &n;
    }
  return nullptr;
}
static void updateHungry() {
  bool any = false;
  for (auto &n : proc->nbrs)
    any |= n.hungry;
  proc->anyHungry.store(any, std::memory_order_relaxed);
}

// Sends the neighbor up to "want" seeds, the oldest of the PEs in turn.
static int sendBatch(Neighbor &n, int want, int load) {
  std::vector<std::pair<char *, int>> picked;
  size_t bytes = BATCH_BODY;
  int size = static_cast<int>(proc->deques.size()), empty = 0;
  while ((int)picked.size() < want && bytes < (size_t)BATCH_BYTES && empty <= size) {
    char *msg = proc->gather == size ? takeCentral() : proc->deques[proc->gather].steal();
    proc->gather = (proc->gather + 1) % (size + 1);
    if (!msg) {
      ++empty;
      continue;
    }
    empty = 0;
    int len, queueing, priobits;
    unsigned int *prioptr;
    CldPackFn pfn;
    int infofn = CmiGetInfo(msg);
    CldInfoFn ifn = (CldInfoFn)CmiHandlerToFunction(infofn);
    ifn(msg, &pfn, &len, &queueing, &priobits, &prioptr);
    if (pfn) {
      pfn((void **)&msg);
      CmiSetInfo(msg, infofn);
      ifn(msg, &pfn, &len, &queueing, &priobits, &prioptr);
    }
    picked.push_back({msg, len});
    bytes += ALIGN_BYTES + alignUp(len);
  }
  int count = static_cast<int>(picked.size());
  if (count == 0)
    return 0;
  BatchHeader *batch = (BatchHeader *)CmiAlloc((int)bytes);
  char *p = (char *)batch + BATCH_BODY;
  for (auto &seed : picked) {
    *(int *)p = seed.second;
    std::memcpy(p + ALIGN_BYTES, seed.first, seed.second);
    p += ALIGN_BYTES + alignUp(seed.second);
    CmiFree(seed.first);
  }
  batch->count = count;
  batch->report = reportTo(n, std::max(0, load - count));
  CmiSetHandler(batch, BatchHandlerIndex);
  CmiSyncNodeSendAndFree(n.node, (int)bytes, (char *)batch);
  n.load += count;
  n.hungry = false;
  statRemote += count;
  ++statBatches;
  return count;
}

// Averages this process with its neighbors: sends each one below the average its
// deficit. At a tick, tells the others the load.
static void exchange(bool tick) {
  size_t k = proc->nbrs.size();
  int load = processLoad();
  long sum = load;
  for (auto &n : proc->nbrs)
    sum += n.load;
  int avg = static_cast<int>((sum + k) / (k + 1));
  size_t first = proc->next++;
  for (size_t j = 0; j < k && load > avg; ++j) {
    Neighbor &n = proc->nbrs[(first + j) % k];
    if (n.load < avg)
      load -= sendBatch(n, std::min({avg - n.load, load - avg, batchMax}), load);
  }
  if (tick)
    for (auto &n : proc->nbrs)
      if (n.lastSent != load)
        sendLoad(n, load, false);
  updateHungry();
}

static void exchangeIfDue() {
  if (proc->nbrs.empty())
    return;
  double now = CmiWallTimer();
  long tick = static_cast<long>(now * 1e6 / period);
  long last = proc->lastTick.load(std::memory_order_relaxed);
  if (tick != last && proc->lastTick.compare_exchange_strong(last, tick)) {
    std::lock_guard<std::mutex> g(proc->exchangeLock);
    exchange(true);
  } else if (mine->size() > 1 && proc->anyHungry.load(std::memory_order_relaxed) &&
             now - proc->lastTry.load(std::memory_order_relaxed) > HUNGRY_GAP) {
    std::unique_lock<std::mutex> g(proc->exchangeLock, std::try_to_lock);
    if (g.owns_lock()) {
      proc->lastTry.store(now, std::memory_order_relaxed);
      exchange(false);
    }
  }
}

static void ask() {
  if (proc->asked.load(std::memory_order_relaxed) || proc->asked.exchange(true))
    return;
  std::lock_guard<std::mutex> g(proc->exchangeLock);
  for (auto &n : proc->nbrs)
    sendLoad(n, 0, true);
}

static void LoadHandler(void *v) {
  LoadMsg *m = (LoadMsg *)v;
  {
    std::lock_guard<std::mutex> g(proc->exchangeLock);
    Neighbor *n = applyReport(m->report);
    if (n && m->hungry && n->load == 0)
      n->hungry = true;
    if (m->hungry)
      exchange(false);
  }
  CmiFree(m);
}

static void BatchHandler(void *v) {
  BatchHeader *batch = (BatchHeader *)v;
  std::vector<char *> seeds;
  char *p = (char *)batch + BATCH_BODY;
  for (int k = 0; k < batch->count; ++k) {
    int len = *(int *)p;
    char *seed = (char *)CmiAlloc(len);
    std::memcpy(seed, p + ALIGN_BYTES, len);
    p += ALIGN_BYTES + alignUp(len);
    seeds.push_back(seed);
  }
  {
    std::lock_guard<std::mutex> g(proc->centralLock);
    proc->central.insert(proc->central.end(), seeds.begin(), seeds.end());
    proc->centralSize.fetch_add(batch->count, std::memory_order_relaxed);
  }
  {
    std::lock_guard<std::mutex> g(proc->exchangeLock);
    Neighbor *n = applyReport(batch->report);
    if (n)
      n->lastSent += batch->count; // the sender counts them as this process's
    exchange(false); // seeds go on to neighbors that have none
  }
  proc->asked.store(false, std::memory_order_relaxed);
  statImported += batch->count;
  CmiFree(batch);
}

// ---------------------------------------------------------------------------
// Scheduler interface (cldb.h)
// ---------------------------------------------------------------------------
void *CldTakeSeed() {
  exchangeIfDue();
  char *msg = mine->pop();
  if (!msg && QueueEmpty(CpvAccess(CsdSchedQueue))) {
    int size = static_cast<int>(proc->deques.size());
    int me = CmiMyRank();
    for (int k = 0; k < TRIES_PER_CALL && !msg; ++k) {
      if (++tries % CENTRAL_EVERY == 0 || size == 1) {
        msg = takeCentral();
      } else {
        victim = (victim + 1) % size;
        if (victim == me)
          victim = (victim + 1) % size;
        msg = proc->deques[victim].steal();
      }
      if (msg)
        ++statStolen;
      else
        ++failed;
    }
    if (!msg && failed > size + CENTRAL_EVERY && !proc->nbrs.empty())
      ask();
  }
  if (!msg)
    return nullptr;
  failed = 0;
  if (proc->asked.load(std::memory_order_relaxed))
    proc->asked.store(false, std::memory_order_relaxed);
  ++statRun;
  return msg;
}
int CldSeedCount() { return mine->size(); }
int CldSeedPollWeight() { return seedWeight; }
void CldPlaceSeed(void *msg, int infofn) {
  CmiSetInfo(msg, infofn);
  mine->push(static_cast<char *>(msg));
  ++statCreated;
}
void CldPlaceNodeSeed(void *msg, int infofn) { CldPlaceSeed(msg, infofn); }

// ---------------------------------------------------------------------------
// Init / exit
// ---------------------------------------------------------------------------
static void findNeighbors() { // with exchangeLock held
  int N = CmiNumNodes(), me = CmiMyNode();
  std::vector<int> row;
  if (N - 1 <= cldC) {
    for (int p = 0; p < N; ++p)
      if (p != me)
        row.push_back(p);
  } else {
    RegularGraph g(N, cldC, CLD_GRAPH_SEED);
    row = g.neighbors(me);
  }
  proc->nbrs.clear();
  for (int p : row) {
    Neighbor n;
    n.node = p;
    proc->nbrs.push_back(n);
  }
  proc->next = me;
  proc->lastNumber = 0;
  updateHungry();
}

void CldRescale() {
  if (CmiMyRank() != 0)
    return;
  std::lock_guard<std::mutex> g(proc->exchangeLock);
  ++proc->pass;
  findNeighbors();
}

void CldModuleInit(char **argv) {
  CldModuleGeneralInit(argv);
  BatchHandlerIndex = CmiRegisterHandler((CmiHandler)BatchHandler);
  LoadHandlerIndex = CmiRegisterHandler((CmiHandler)LoadHandler);
  CmiGetArgIntDesc(argv, "+cldC", &cldC,
                   "seed balancer: neighbors per process, an even number from 4 to 64");
  CmiGetArgIntDesc(argv, "+cldPeriod", &period,
                   "seed balancer: time between load exchanges, in microseconds");
  CmiGetArgIntDesc(argv, "+cldBatchMax", &batchMax,
                   "seed balancer: most seeds in one message");
  CmiGetArgIntDesc(argv, "+cldSeedWeight", &seedWeight,
                   "seed balancer: weight of the seed queue in the slot table");
  seedStats = CmiGetArgFlagDesc(argv, "+cldSeedStats",
                                "seed balancer: print counts per PE at exit");
  if (cldC < 4 || cldC > 64 || cldC % 2 || period < 1 || batchMax < 1 || seedWeight < 1)
    CmiAbort("Seed balancer: +cldC must be even and from 4 to 64, and +cldPeriod, "
             "+cldBatchMax and +cldSeedWeight at least 1\n");
  std::call_once(procOnce, [] {
    proc = new Process(CmiMyNodeSize());
    findNeighbors();
  });
  mine = &proc->deques[CmiMyRank()];
  victim = CmiMyRank();
  tries = CmiMyRank(); // not all to the central queue at once
}

void CldCallback() {
  if (seedStats)
    CmiPrintf("Seed balancer> PE %d: created %ld run %ld imported %ld exported %ld "
              "remote %ld batches %ld status %ld left %d\n",
              CmiMyPe(), statCreated, statRun, statImported, statStolen, statRemote,
              statBatches, statStatus, mine->size());
}
