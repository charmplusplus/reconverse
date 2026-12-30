// Seeds with priorities run in priority order, with every strategy. PE 0 creates
// N seeds with integer priorities (IFIFO), N with long ones (LFIFO) and N
// without, in a mixed order, before any runs. Each must run once. On one
// PE each kind with priorities must run in its order; with more PEs each PE
// takes from several queues, so only a single PE's order is certain. The
// balancer's own queue, which has no priorities, must get only those without.
#include "converse.h"
#include "cldb.h"
#include <cstring>
#include <vector>

static const int N = 100;
static const int kKinds = 3;

struct Msg {
  CmiMessageHeader header;
  int kind, rank; // rank: its place in the order of its kind
  union {
    int i;
    long long l;
    unsigned int words[2];
  } prio;
};

CpvDeclare(int, seedIdx);
CpvDeclare(int, infoIdx);
CpvDeclare(int, doneIdx);
CpvDeclare(int, exitIdx);

static void info_fn(void *v, CldPackFn *pfn, int *len, int *queueing,
                    int *priobits, unsigned int **prioptr) {
  static const int strategy[kKinds] = {CQS_QUEUEING_IFIFO, CQS_QUEUEING_LFIFO,
                                       CQS_QUEUEING_FIFO};
  Msg *m = (Msg *)v;
  *pfn = NULL;
  *len = (int)sizeof(Msg);
  *queueing = strategy[m->kind];
  *priobits = m->kind == 2 ? 0 : m->kind == 1 ? 64 : 32;
  *prioptr = m->prio.words;
}

static void seed_handler(void *v) {
  if (CmiNumPes() == 1) {
    static int next[kKinds];
    Msg *m = (Msg *)v;
    if (m->kind != 2 && m->rank != next[m->kind]++)
      CmiAbort("seed_priority: kind %d: seed %d ran as number %d\n", m->kind,
               m->rank, next[m->kind] - 1);
  }
  CmiSetHandler(v, CpvAccess(doneIdx));
  CmiSyncSendAndFree(0, sizeof(Msg), v);
}

static void done_handler(void *v) {
  static int done = 0;
  static std::vector<char> ran(N * kKinds, 0);
  Msg *m = (Msg *)v;
  if (ran[m->kind * N + m->rank]++)
    CmiAbort("seed_priority: kind %d: seed %d ran twice\n", m->kind, m->rank);
  CmiFree(v);
  if (++done < N * kKinds) return;
  CmiPrintf("seed_priority passed\n");
  Msg *e = (Msg *)CmiAlloc(sizeof(Msg));
  CmiSetHandler(e, CpvAccess(exitIdx));
  CmiSyncBroadcastAllAndFree(sizeof(Msg), e);
}

static void exit_handler(void *v) {
  CmiFree(v);
  CsdExitScheduler();
}

static void start(int, char **) {
  CpvInitialize(int, seedIdx);
  CpvInitialize(int, infoIdx);
  CpvInitialize(int, doneIdx);
  CpvInitialize(int, exitIdx);
  CpvAccess(seedIdx) = CmiRegisterHandler((CmiHandler)seed_handler);
  CpvAccess(infoIdx) = CldRegisterInfoFn(info_fn);
  CpvAccess(doneIdx) = CmiRegisterHandler((CmiHandler)done_handler);
  CpvAccess(exitIdx) = CmiRegisterHandler((CmiHandler)exit_handler);
  if (CmiMyPe() != 0) return;
  for (int i = 0; i < N * kKinds; i++) {
    Msg *m = (Msg *)CmiAlloc(sizeof(Msg));
    m->kind = i % kKinds;
    m->rank = i / kKinds * 37 % N; // 37 and N have no common factor
    // below and above 0; the long ones do not fit into an int
    if (m->kind == 0)
      m->prio.i = m->rank - N / 2;
    else
      m->prio.l = (m->rank - N / 2) * 0x100000000LL;
    CmiSetHandler(m, CpvAccess(seedIdx));
    if (i % 2)
      CldEnqueue(CLD_ANYWHERE, m, CpvAccess(infoIdx));
    else
      CldNodeEnqueue(CLD_ANYWHERE, m, CpvAccess(infoIdx));
  }
  const int queued = strcmp(CldGetStrategy(), "rand") ? N : 0;
  if (CldSeedCount() != queued)
    CmiAbort("seed_priority: %d seeds in the balancer's queue, not %d\n",
             CldSeedCount(), queued);
}

int main(int argc, char **argv) {
  ConverseInit(argc, argv, start, 0, 0);
  return 0;
}
