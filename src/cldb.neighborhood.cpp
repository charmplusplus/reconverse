// Neighborhood-averaging seed balancer over a C-regular random graph.
//
//  - Every PE is a vertex of a C-regular random graph. The graph is generated
//    from a fixed seed, so each PE computes the same one and keeps its own row.
//  - A message enqueued with CLD_ANYWHERE (a seed) waits in the deque of the
//    PE that created it. The PE runs the newest seed first, which walks a
//    divide-and-conquer tree depth first, and exports the oldest ones, which
//    are the largest subtrees.
//  - The load of a PE is the seeds in its deque plus the messages in its
//    scheduler queue. A PE above the average of itself and its neighbors sends
//    each neighbor below it its deficit, as one message holding a batch of
//    seeds. Only seeds move, so the average is that of the seeds spread on top
//    of the messages (levelOf).
//  - Neighbors in the PE's own process come first (+cldLocalC). Between
//    processes, the loads of such groups are compared, not single PEs.
//  - A PE learns its neighbors' loads from the batches and from status
//    messages. A PE sends a status, if its load has changed, once in each
//    +cldStatusPeriod of the clock, so all PEs do it at about the same time, and
//    at once when its load has halved.
//
// Only the owner touches its deque: seeds from a neighbor arrive as an
// ordinary message whose handler runs on this PE. There are no locks.
//
// The schedulers call CldTakeSeed (cldb.h), which checks the balance and then
// returns the newest seed. The deque has no priorities, so a seed that has one
// does not enter it: it is placed at random, as in cldb.rand.cpp.
//
// Options: see parseOptions. Design notes: doc/internals/seed-balancing.md.

#include "cldb.h"
#include "cldb_regular_graph.h"
#include "converse_internal.h"
#include <algorithm>
#include <climits>
#include <cstring>
#include <deque>
#include <limits>
#include <utility>
#include <vector>

const char *CldGetStrategy() { return "neighborhood"; }

// ---------------------------------------------------------------------------
// Per-PE state (one scheduler thread per PE)
// ---------------------------------------------------------------------------

static thread_local std::deque<char *> seedDeque; // top = back, bottom = front
static thread_local std::vector<int> nbrs;        // neighbor PE ids
static thread_local int nLocal = 0; // the first ones, in this process
// The work of a PE, or of a process per PE. Messages cannot move, seeds can.
struct Load {
  int messages;
  int total; // messages and seeds
};
static thread_local std::vector<Load> nbrLoad;    // last known load per nbr
static thread_local std::vector<Load> lastSent;   // last load sent per nbr

// Every status and batch reports the sender's load (see loadFor). Two messages from one PE
// may run here in the other order, so a report has a number, which grows from
// one to the next, and one older than the last applied is ignored: a PE that
// reported 0 has nothing more to say, and an older load applied after it would
// stay. A report from before the last rescale is ignored too.
struct LoadReport {
  int srcPe;
  Load load;
  unsigned int number;
  int pass; // the job's rescale pass (CmiRescalePass) when it was sent
};
static thread_local unsigned int lastNumber = 0;           // of this PE's reports
static thread_local std::vector<unsigned int> nbrReported; // last applied
static thread_local int pass = 0;

// The statuses' period, counted from the start of the program, in which this PE
// last checked the balance.
static thread_local long lastTick = 0;
// Where the next export round starts, in this process and in others. Starting
// at the rank keeps PEs of a process from all choosing the same neighbor.
static thread_local int nextLocal = 0, nextRemote = 0;
// Something changed since the last balance check: the deque, the queue length, a
// neighbor's load, or a new status period began. An idle PE calls CldTakeSeed many times per
// scheduler iteration, and without a change the check has nothing to do.
static thread_local bool balanceDue = false;
// Whether the last check left a neighbor with an old load, to be told in the
// next period.
static thread_local bool statusOwed = false;

static thread_local int CldSeedBatchHandlerIndex;
static thread_local int CldStatusHandlerIndex;
static thread_local int CldAskHandlerIndex;
static thread_local int CldRefusalHandlerIndex;

// knobs (same values on every PE; parsed from the command line)
static thread_local int cldC = 6;
static thread_local int cldLocalC = 4; // 0: no preference for this process
static thread_local int statusPeriod = 3000; // microseconds
static thread_local int batchMax = 64;
// A batch to another process also stops growing at this size.
static constexpr int BATCH_BYTES = 65536;
static thread_local int seedWeight = 8;
static thread_local bool seedStats = false;
// Experiment: a PE whose load is below askBelow asks neighbors for seeds, askWidth
// of them at a time, and one more for each refusal. Each is asked once; the next
// round starts when seeds have arrived, or in the next status period.
static thread_local int askWidth = 0; // 0: never ask
static thread_local int askBelow = 2;
static thread_local int tellHalved = 1; // 0: no status at once when the load has halved

// stats
static thread_local long statSeedsLocal = 0;    // seeds enqueued by this PE
static thread_local long statSeedsExecuted = 0; // seeds run on this PE
static thread_local long statSeedsImported = 0;
static thread_local long statSeedsExported = 0;
static thread_local long statSeedsRemote = 0; // exported to another process
static thread_local long statBatches = 0;
static thread_local long statStatusMsgs = 0;
static thread_local long statAsks = 0, statRefusals = 0; // sent, received
static thread_local size_t statMaxLoad = 0; // longest deque

// ---------------------------------------------------------------------------
// Message formats
// ---------------------------------------------------------------------------

struct StatusMsg {
  char core[CmiMsgHeaderSizeBytes];
  LoadReport report;
};

// The seeds for one neighbor. Within a process the header is followed by
// pointers to them. For another process it is followed by the seeds, each
// packed, as an ALIGN_BYTES record holding the length and then the bytes.
struct BatchHeader {
  char core[CmiMsgHeaderSizeBytes];
  LoadReport report; // the sender's load (loadFor) after this export
  int count;
  int pointers; // whether it holds pointers
  int reply;    // whether it answers a request for seeds
};

static size_t alignUp(size_t x) {
  return (x + ALIGN_BYTES - 1) & ~(size_t)(ALIGN_BYTES - 1);
}
static const size_t BATCH_BODY = alignUp(sizeof(BatchHeader));

// ---------------------------------------------------------------------------
// Load bookkeeping helpers
// ---------------------------------------------------------------------------

// Messages that wait in this PE's own scheduler queue count as load, from the
// first seed on this PE. After QUIET_AFTER balance checks that saw the queue
// length change while the PE had no seed, the PE goes quiet: it keeps the last
// length until the queue is empty, and then 0 until it has a seed again. So a
// program that creates no seeds sends no status messages. (If a quiet PE
// reported 0 with messages waiting, it would be sent seeds, count its messages
// again, and send the seeds back, over and over.)
static const int QUIET_AFTER = 256;
static thread_local int sinceSeed = QUIET_AFTER;
static thread_local int queueSeen = 0; // queueLength() at the last check

static inline int queueLength() {
  int length = QueueSize(CpvAccess(CsdSchedQueue));
  return sinceSeed < QUIET_AFTER || length == 0 ? length : queueSeen;
}
static inline int mySeeds() { return static_cast<int>(seedDeque.size()); }
static inline Load myLoad() {
  int messages = queueLength();
  return {messages, messages + mySeeds()};
}

// The level that "mine" and neighbors [begin, end) reach if their seeds are
// spread evenly on top of their messages, rounded up. One whose messages alone
// are above the level gets no seeds and does not raise the level for the others.
// Without messages it is the average load.
static int levelOf(Load mine, int begin, int end) {
  long seeds = mine.total - mine.messages;
  int fewest = mine.messages;
  for (int i = begin; i < end; ++i) {
    seeds += nbrLoad[i].total - nbrLoad[i].messages;
    fewest = std::min(fewest, nbrLoad[i].messages);
  }
  if (seeds == 0) // not rounded up, so that 0 means that a PE is idle
    return fewest;
  // Leaving out those above the level lowers it, until none is above.
  long level = std::numeric_limits<int>::max();
  for (;;) {
    long sum = seeds, count = 0;
    auto add = [&](int messages) {
      if (messages <= level) {
        sum += messages;
        ++count;
      }
    };
    add(mine.messages);
    for (int i = begin; i < end; ++i)
      add(nbrLoad[i].messages);
    long next = (sum + count - 1) / count;
    if (next >= level)
      return static_cast<int>(level);
    level = next;
  }
}

// The load that neighbor i is told, and that is compared with its load. For a
// neighbor in another process it is the level of this PE and its neighbors in
// this process, so 0 if none has a seed and one has no messages: a PE that is
// empty for a moment gets its next seeds from its own process.
static Load loadFor(int i) {
  Load load = myLoad();
  if (i < nLocal)
    return load;
  int level = levelOf(load, 0, nLocal);
  for (int k = 0; k < nLocal; ++k)
    load.messages = std::min(load.messages, nbrLoad[k].messages);
  return {load.messages, level};
}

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
  sinceSeed = 0;
  balanceDue = true;
}

// The load to report in a message to neighbor i.
static LoadReport reportTo(int i) {
  Load load = loadFor(i);
  lastSent[i] = load;
  return {CmiMyPe(), load, ++lastNumber, pass};
}

// Applies a report. Returns the neighbor's index, or -1 if the report is from
// before the last rescale. (No PE handles a message between the rescale point
// and its CldRescale, so none can be from a later pass.)
static int applyReport(const LoadReport &r) {
  if (r.pass != pass)
    return -1;
  int i = nbrIndexOf(r.srcPe);
  if (i >= 0 && (int)(r.number - nbrReported[i]) > 0) {
    nbrReported[i] = r.number;
    nbrLoad[i] = r.load;
  }
  return i;
}

static long currentTick() {
  return static_cast<long>(CmiWallTimer() * 1e6 / statusPeriod);
}

// Statuses sent at every change cost a tree of small seeds more than they gain:
// neighbors traded seeds all the time, although all of them had enough. But a
// neighbor that believes this PE has many more seeds than it has counts them in
// the level, and may send nothing, also to others. The next check may be a long
// seed away. So a load that has halved, or become 0, is told at once.
// Returns whether the neighbor is still owed a status.
static bool sendStatusIfStale(int i, Load load, bool newTick) {
  Load last = lastSent[i];
  if (load.total == last.total && load.messages == last.messages)
    return false;
  if (!newTick && (!tellHalved || load.total > last.total / 2))
    return true;
  StatusMsg *m = (StatusMsg *)CmiAlloc(sizeof(StatusMsg));
  m->report = reportTo(i);
  CmiSetHandler(m, CldStatusHandlerIndex);
  CmiSyncSendAndFree(nbrs[i], sizeof(StatusMsg), (char *)m);
  ++statStatusMsgs;
  return false;
}

// ---------------------------------------------------------------------------
// Export
// ---------------------------------------------------------------------------

// Sends neighbor nbrIdx up to `want` seeds, the oldest first, as one message.
// The caller has at least `want` of them, and `want` is at least 1.
static void exportBatch(int nbrIdx, int want, bool reply = false) {
  int destPe = nbrs[nbrIdx];
  BatchHeader *batch;
  size_t bytes = BATCH_BODY;
  int count = 0;

  if (CmiNodeOf(destPe) == CmiMyNode()) {
    bytes += want * sizeof(char *);
    batch = (BatchHeader *)CmiAlloc((int)bytes);
    char **seeds = (char **)((char *)batch + BATCH_BODY);
    for (; count < want; ++count) {
      seeds[count] = seedDeque.front();
      seedDeque.pop_front();
    }
    batch->pointers = 1;
  } else {
    // A copy of an unpacked Charm++ envelope is useless: it holds pointers. So
    // every seed is packed first; the handler that runs it unpacks it.
    std::vector<std::pair<char *, int>> picked;
    while (count < want && (count == 0 || bytes < (size_t)BATCH_BYTES)) {
      char *msg = seedDeque.front();
      seedDeque.pop_front();
      int len, queueing, priobits;
      unsigned int *prioptr;
      CldPackFn pfn;
      int infofn = CmiGetInfo(msg);
      CldInfoFn ifn = (CldInfoFn)CmiHandlerToFunction(infofn);
      ifn(msg, &pfn, &len, &queueing, &priobits, &prioptr);
      if (pfn) {
        pfn((void **)&msg);
        CmiSetInfo(msg, infofn); // it may be a new message
        ifn(msg, &pfn, &len, &queueing, &priobits, &prioptr);
      }
      picked.push_back({msg, len});
      bytes += ALIGN_BYTES + alignUp(len);
      ++count;
    }
    if (bytes > INT_MAX)
      CmiAbort("Seed balancer: a message of %d bytes is too large to move\n",
               picked.back().second);
    batch = (BatchHeader *)CmiAlloc((int)bytes);
    char *p = (char *)batch + BATCH_BODY;
    for (auto &seed : picked) {
      *(int *)p = seed.second;
      std::memcpy(p + ALIGN_BYTES, seed.first, seed.second);
      p += ALIGN_BYTES + alignUp(seed.second);
      CmiFree(seed.first);
    }
    batch->pointers = 0;
    statSeedsRemote += count;
  }
  batch->report = reportTo(nbrIdx);
  batch->count = count;
  batch->reply = reply;
  CmiSetHandler(batch, CldSeedBatchHandlerIndex);
  CmiSyncSendAndFree(destPe, (int)bytes, (char *)batch);

  statSeedsExported += count;
  ++statBatches;
  // Count them as the neighbor's from now on, so that the next check does not
  // send them again. The neighbor does the same to its lastSent.
  nbrLoad[nbrIdx].total += count;
}

// Neighborhood averaging (Saletore, DMCC'90, Fig. 3) with neighbors
// [begin, end): if this PE is above the level of itself and them, raise each
// one below the level toward it. The level is rounded up: rounded down, a PE
// with fewer seeds than it has neighbors, all idle, computed 0 and sent nothing.
// Rounded up, the sender keeps at least the level, or only messages, and no
// neighbor is raised above it, so seeds are not sent back and forth.
static void levelWith(int begin, int end, int &next) {
  int n = end - begin;
  Load mine = loadFor(begin);
  int level = levelOf(mine, begin, end);
  auto spare = [&] { return std::min(myLoad().total - level, mySeeds()); };
  if (mine.total <= level || spare() <= 0)
    return;
  // Start at another neighbor each time: a small surplus reaches only the
  // first ones.
  int first = next;
  next = (next + 1) % n;
  for (int k = 0; k < n && spare() > 0; ++k) {
    int i = begin + (first + k) % n;
    // The whole deficit, in as many batches as it takes: the next check may be
    // a long seed away.
    while (nbrLoad[i].total < level && spare() > 0)
      exportBatch(i, std::min({level - nbrLoad[i].total, spare(), batchMax}));
  }
}

// ---------------------------------------------------------------------------
// Asking for seeds
// ---------------------------------------------------------------------------

static thread_local int asksOut = 0;            // requests without an answer
static thread_local std::vector<char> asked;    // in this round, per neighbor
static thread_local long askTick = -1;          // when the round started
static thread_local int nextAsk = 0;

static void startAskRound() {
  std::fill(asked.begin(), asked.end(), 0);
  askTick = currentTick();
}

// Who to ask: one that last reported at least two seeds, in this process
// first, and then the one with the most; otherwise any, this process first.
static int chooseVictim() {
  int n = static_cast<int>(nbrs.size()), best = -1;
  long bestKey = -1;
  for (int k = 0; k < n; ++k) {
    int i = (nextAsk + k) % n;
    if (asked[i])
      continue;
    long seeds = std::max(0, nbrLoad[i].total - nbrLoad[i].messages);
    long key = (seeds >= 2 ? 1L << 40 : 0) + (i < nLocal ? 1L << 36 : 0) + seeds;
    if (key > bestKey) {
      bestKey = key;
      best = i;
    }
  }
  if (n > 0)
    nextAsk = (nextAsk + 1) % n;
  return best;
}

static void askIfLow() {
  if (askWidth == 0 || sinceSeed >= QUIET_AFTER || myLoad().total >= askBelow)
    return;
  if (asksOut == 0 && currentTick() != askTick)
    startAskRound();
  while (asksOut < askWidth) {
    int i = chooseVictim();
    if (i < 0)
      return;
    asked[i] = 1;
    ++asksOut;
    ++statAsks;
    StatusMsg *m = (StatusMsg *)CmiAlloc(sizeof(StatusMsg));
    m->report = reportTo(i);
    CmiSetHandler(m, CldAskHandlerIndex);
    CmiSyncSendAndFree(nbrs[i], sizeof(StatusMsg), (char *)m);
  }
}

// Gives half of this PE's seeds. It keeps a single one: it would run it next.
static void CldAskHandler(void *vmsg) {
  StatusMsg *m = static_cast<StatusMsg *>(vmsg);
  int i = applyReport(m->report);
  if (i < 0) { // from before a rescale
    CmiFree(m);
    return;
  }
  balanceDue = true;
  int give = std::min(mySeeds() / 2, batchMax);
  if (give > 0) {
    CmiFree(m);
    exportBatch(i, give, true);
    return;
  }
  m->report = reportTo(i);
  CmiSetHandler(m, CldRefusalHandlerIndex);
  CmiSyncSendAndFree(nbrs[i], sizeof(StatusMsg), (char *)m);
}

static void CldRefusalHandler(void *vmsg) {
  StatusMsg *m = static_cast<StatusMsg *>(vmsg);
  if (applyReport(m->report) >= 0) {
    --asksOut;
    ++statRefusals;
    balanceDue = true;
  }
  CmiFree(m);
  askIfLow();
}

// Neighbors in this process come first; what is then still surplus goes to
// other processes in the same check, since the next one is only after the seed
// that this PE takes now.
static void balance(long tick) {
  bool newTick = tick != lastTick;
  lastTick = tick;
  balanceDue = false;
  if (queueLength() != queueSeen) {
    queueSeen = queueLength();
    if (seedDeque.empty())
      ++sinceSeed;
  }
  int n = static_cast<int>(nbrs.size());
  levelWith(0, nLocal, nextLocal);
  levelWith(nLocal, n, nextRemote);
  Load group = loadFor(nLocal); // the same for all neighbors in other processes
  statusOwed = false;
  for (int i = 0; i < n; ++i)
    if (sendStatusIfStale(i, i < nLocal ? myLoad() : group, newTick))
      statusOwed = true;
}

// ---------------------------------------------------------------------------
// Scheduler interface (cldb.h)
// ---------------------------------------------------------------------------

// The balance check comes before the take, so a PE that is about to run a long
// seed first sends away what its neighbors lack. In a program without seeds this
// returns before it reads the clock: an idle PE calls it between progress polls.
void *CldTakeSeed() {
  if (!balanceDue && !statusOwed && sinceSeed >= QUIET_AFTER && queueSeen == 0)
    return nullptr; // quiet, with a load of 0 that every neighbor knows
  long tick = currentTick();
  if (balanceDue || queueLength() != queueSeen || tick != lastTick)
    balance(tick);
  if (seedDeque.empty()) {
    askIfLow();
    return nullptr;
  }
  char *msg = seedDeque.back();
  seedDeque.pop_back();
  balanceDue = true;
  ++statSeedsExecuted;
  askIfLow(); // before the seed runs, so that the answer comes meanwhile
  return msg;
}

int CldSeedCount() { return mySeeds(); }

int CldSeedPollWeight() { return seedWeight; }

// ---------------------------------------------------------------------------
// Message handlers
// ---------------------------------------------------------------------------

// A PE with messages in its queue calls CldTakeSeed only when the scheduler
// comes to the seeds, which can be many messages later. It looks at the balance
// when a report or seeds arrive, so that its seeds do not wait behind its
// messages. A PE without seeds has nothing to send: if it answered each status
// with its new queue length, the statuses would cause each other.
static void balanceIfBusy() {
  if (!seedDeque.empty() && queueLength() > 0)
    balance(currentTick());
}

static void CldStatusHandler(void *vmsg) {
  StatusMsg *m = static_cast<StatusMsg *>(vmsg);
  applyReport(m->report);
  balanceDue = true;
  CmiFree(m);
  balanceIfBusy();
}

static void CldSeedBatchHandler(void *vmsg) {
  BatchHeader *batch = static_cast<BatchHeader *>(vmsg);
  int i = applyReport(batch->report);
  if (i >= 0) {
    // The sender added these seeds to its record of this PE's load. Without
    // this, a PE that is sent one seed, runs it and is empty again would see
    // no change to report, and the sender would believe it has a seed forever.
    lastSent[i].total += batch->count;
    if (batch->reply)
      --asksOut;
    startAskRound();
  }
  char *p = (char *)batch + BATCH_BODY;
  for (int k = 0; k < batch->count; ++k) {
    char *seed;
    if (batch->pointers) {
      seed = ((char **)p)[k];
    } else {
      // Copied out, so that a seed that waits does not hold a receive buffer.
      int len = *(int *)p;
      seed = (char *)CmiAlloc(len);
      std::memcpy(seed, p + ALIGN_BYTES, len);
      p += ALIGN_BYTES + alignUp(len);
    }
    pushSeed(seed, importTop);
  }
  statSeedsImported += batch->count;
  CmiFree(batch);
  balanceIfBusy();
}

void CldPlaceSeed(void *msg, int infofn) {
  // the scheduler's queues keep priorities, the deque does not
  if (CldHasPriority(msg, infofn)) {
    CldPlaceRandom(msg, infofn);
    return;
  }
  CmiSetInfo(msg, infofn);
  pushSeed(static_cast<char *>(msg), true);
  ++statSeedsLocal;
}

// Any PE of any process will do, so also any PE.
void CldPlaceNodeSeed(void *msg, int infofn) {
  if (CldHasPriority(msg, infofn))
    CldPlaceNodeRandom(msg, infofn);
  else
    CldPlaceSeed(msg, infofn);
}

// ---------------------------------------------------------------------------
// Init / exit
// ---------------------------------------------------------------------------

static void parseOptions(char **argv) {
  CmiGetArgIntDesc(argv, "+cldC", &cldC,
                   "seed balancer: neighbors per PE, an even number from 4 to 64");
  CmiGetArgIntDesc(argv, "+cldLocalC", &cldLocalC,
                   "seed balancer: neighbors in the PE's own process, besides "
                   "those of +cldC, an even number from 4 to 64, or 0 for no "
                   "preference for the own process");
  CmiGetArgIntDesc(argv, "+cldStatusPeriod", &statusPeriod,
                   "seed balancer: a PE whose load has changed tells its "
                   "neighbors once in this many microseconds, and at once when "
                   "it has halved");
  CmiGetArgIntDesc(argv, "+cldBatchMax", &batchMax,
                   "seed balancer: most seeds in one message");
  CmiGetArgIntDesc(argv, "+cldSeedWeight", &seedWeight,
                   "seed balancer: weight of the seed queue in the scheduler's "
                   "slot table");
  CmiGetArgIntDesc(argv, "+cldAsk", &askWidth, "seed balancer: requests for seeds at a time");
  CmiGetArgIntDesc(argv, "+cldAskBelow", &askBelow, "seed balancer: ask when the load is below this");
  CmiGetArgIntDesc(argv, "+cldTellHalved", &tellHalved, "seed balancer: 0: no status at once for a halved load");
  seedStats = CmiGetArgFlagDesc(argv, "+cldSeedStats",
                                "seed balancer: print counts per PE at exit");
  importTop = CmiGetArgFlagDesc(argv, "+cldImportTop",
                                "seed balancer: run the seeds a PE was sent "
                                "before its own");
  // With 2 neighbors the graph is a set of rings, most often more than one, and
  // seeds would not leave the ring they are created in.
  // Every PE builds the whole graph, which is slow with very many.
  if (cldLocalC != 0 && (cldLocalC < 4 || cldLocalC > 64 || cldLocalC % 2))
    CmiAbort("Seed balancer: +cldLocalC must be 0, or even and from 4 to 64\n");
  if (cldC < 4 || cldC > 64 || cldC % 2 || statusPeriod < 1 || batchMax < 1 ||
      seedWeight < 1)
    CmiAbort("Seed balancer: +cldC must be even and from 4 to 64, "
             "+cldStatusPeriod, +cldBatchMax and +cldSeedWeight at least 1\n");
}

// Vertex me's neighbors in the C-regular graph of N vertices.
static std::vector<int> graphRow(int N, int C, int me) {
  std::vector<int> row;
  if (N - 1 <= C) {
    // Too few for a simple C-regular graph: all the others.
    for (int p = 0; p < N; ++p)
      if (p != me)
        row.push_back(p);
    return row;
  }
  RegularGraph g(N, C, CLD_GRAPH_SEED);
  row = g.neighbors(me);
  for (size_t i = 0; i < row.size(); ++i)
    if (row[i] == me || std::find(row.begin(), row.begin() + i, row[i]) != row.begin() + i)
      CmiAbort("Seed balancer: no graph for %d vertices and %d neighbors\n", N, C);
  return row;
}

// This PE's neighbors, for the current number of PEs: its row of a graph of all
// PEs and its row of a graph of the process's PEs, those in this process first.
// With one process, or +cldLocalC 0, only the first graph is used.
static void findNeighbors() {
  int me = CmiMyPe();
  int first = CmiNodeFirst(CmiMyNode()), size = CmiNodeSize(CmiMyNode());
  std::vector<int> all = graphRow(CmiNumPes(), cldC, me);
  nbrs.clear();
  nLocal = 0;
  if (cldLocalC > 0 && CmiNumNodes() > 1) {
    for (int r : graphRow(size, cldLocalC, me - first))
      nbrs.push_back(first + r);
    for (int p : all)
      if (CmiNodeOf(p) == CmiMyNode() && nbrIndexOf(p) < 0)
        nbrs.push_back(p);
    nLocal = static_cast<int>(nbrs.size());
  }
  for (int p : all)
    if (nbrIndexOf(p) < 0)
      nbrs.push_back(p);
  nbrLoad.assign(nbrs.size(), Load{0, 0});
  lastSent.assign(nbrs.size(), Load{0, 0});
  nbrReported.assign(nbrs.size(), 0);
  asked.assign(nbrs.size(), 0);
  asksOut = 0;
  nextAsk = CmiMyRank();
  lastNumber = 0; // the neighbors forget it too; pass tells old reports apart
  int nRemote = static_cast<int>(nbrs.size()) - nLocal;
  nextLocal = nLocal > 0 ? CmiMyRank() % nLocal : 0;
  nextRemote = nRemote > 0 ? CmiMyRank() % nRemote : 0;
  balanceDue = true;
}

// Seeds in this PE's deque stay. Batches that wait in its queues still bring
// their seeds, but what they and waiting statuses say of loads is ignored: the
// records start again from 0 on both sides, and PE numbers may have changed.
void CldRescale() {
  pass = CmiRescalePass(); // not a count: a process that joined missed some
  findNeighbors();
}

void CldModuleInit(char **argv) {
  CldModuleGeneralInit(argv);
  CldSeedBatchHandlerIndex =
      CmiRegisterHandler((CmiHandler)CldSeedBatchHandler);
  CldStatusHandlerIndex = CmiRegisterHandler((CmiHandler)CldStatusHandler);
  CldAskHandlerIndex = CmiRegisterHandler((CmiHandler)CldAskHandler);
  CldRefusalHandlerIndex = CmiRegisterHandler((CmiHandler)CldRefusalHandler);

  parseOptions(argv);
  findNeighbors();
  if (seedStats && CmiMyPe() == 0)
    CmiPrintf("Seed balancer> neighborhood: %d neighbors (%d preferred, in the "
              "same process), statusPeriod %d us, batchMax %d, seedWeight %d\n",
              (int)nbrs.size(), nLocal, statusPeriod, batchMax,
              seedWeight);
}

// Called by every PE at the start of ConverseExit. Over all PEs, exported /
// created is the mean number of hops per seed.
void CldCallback() {
  if (seedStats)
    CmiPrintf("Seed balancer> PE %d: created %ld run %ld imported %ld "
              "exported %ld remote %ld batches %ld status %ld asks %ld refused %ld longest %zu left %d\n",
              CmiMyPe(), statSeedsLocal, statSeedsExecuted, statSeedsImported,
              statSeedsExported, statSeedsRemote, statBatches, statStatusMsgs, statAsks, statRefusals, statMaxLoad,
              mySeeds());
}
