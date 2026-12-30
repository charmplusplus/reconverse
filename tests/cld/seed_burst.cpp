// A PE that creates all the seeds sends its neighbor the whole deficit in one
// balance check, also when that takes several batches. PE 0 creates N seeds, and
// the first one it runs waits until the other PE has run half of them, so PE 0
// makes no second check before that. Run with 2 PEs in one process and
// +cldBatchMax below N / 2.
//
// quiet (2 processes with 2 PEs each, +cldStatusPeriod 1): PE 0 creates one seed
//   and keeps it. PE 1 never has one, but it must tell the other process that the
//   load of its group changed (see the statistics). The seed runs until PE 1 has
//   handled PE 0's status and become idle.
#include "converse.h"
#include "cldb.h"
#include <atomic>
#include <cstring>

static const int N = 40;
static std::atomic<int> ranOnOther{0};
static bool quiet = false;
static std::atomic<bool> idleOnOther{false};

struct Msg {
  CmiMessageHeader header;
};

CpvDeclare(int, seedIdx);
CpvDeclare(int, infoIdx);
CpvDeclare(int, exitIdx);
CpvDeclare(int, askIdx);

static Msg *make(int handler) {
  Msg *m = (Msg *)CmiAlloc(sizeof(Msg));
  m->header.messageSize = sizeof(Msg);
  CmiSetHandler(m, handler);
  return m;
}

static void info_fn(void *, CldPackFn *pfn, int *len, int *queueing,
                    int *priobits, unsigned int **prioptr) {
  static unsigned int prio = 0;
  *pfn = NULL;
  *len = (int)sizeof(Msg);
  *queueing = CQS_QUEUEING_FIFO;
  *priobits = 0;
  *prioptr = &prio;
}

static void exitAll() {
  CmiSyncBroadcastAllAndFree(sizeof(Msg), (char *)make(CpvAccess(exitIdx)));
}

static void idle_fn(void *) { idleOnOther = true; }
static void ask_handler(void *v) {
  CmiFree(v);
  CcdCallOnCondition(CcdPROCESSOR_BEGIN_IDLE, (CcdCondFn)idle_fn, NULL);
}
static void waitFor(bool (*done)()) {
  const double limit = CmiWallTimer() + 30;
  while (!done())
    if (CmiWallTimer() > limit)
      CmiAbort("seed_burst: PE 1 ran %d seeds, idle %d\n", ranOnOther.load(),
               (int)idleOnOther.load());
}

static void seed_handler(void *v) {
  static bool first = true; // PE 0 only
  CmiFree(v);
  if (quiet) {
    if (CmiMyPe() != 0) CmiAbort("seed_burst: the seed ran on PE %d\n", CmiMyPe());
    CmiSyncSendAndFree(1, sizeof(Msg), (char *)make(CpvAccess(askIdx)));
    waitFor([] { return idleOnOther.load(); });
    exitAll();
    return;
  }
  if (CmiMyPe() != 0) {
    ++ranOnOther;
    return;
  }
  if (!first) return;
  first = false;
  waitFor([] { return ranOnOther.load() >= N / 2; });
  if (CldSeedCount() != N / 2 - 1)
    CmiAbort("seed_burst: PE 0 has %d seeds, not %d\n", CldSeedCount(), N / 2 - 1);
  CmiPrintf("seed_burst passed\n");
  exitAll();
}

static void exit_handler(void *v) {
  CmiFree(v);
  CsdExitScheduler();
}

static void start(int, char **) {
  CpvInitialize(int, seedIdx);
  CpvInitialize(int, infoIdx);
  CpvInitialize(int, exitIdx);
  CpvInitialize(int, askIdx);
  CpvAccess(askIdx) = CmiRegisterHandler((CmiHandler)ask_handler);
  CpvAccess(seedIdx) = CmiRegisterHandler((CmiHandler)seed_handler);
  CpvAccess(infoIdx) = CldRegisterInfoFn(info_fn);
  CpvAccess(exitIdx) = CmiRegisterHandler((CmiHandler)exit_handler);
  if (CmiMyPe() == 0)
    for (int i = 0; i < (quiet ? 1 : N); i++)
      CldEnqueue(CLD_ANYWHERE, make(CpvAccess(seedIdx)), CpvAccess(infoIdx));
}

int main(int argc, char **argv) {
  quiet = argc > 1 && !strcmp(argv[1], "quiet");
  ConverseInit(argc, argv, start, 0, 0);
  return 0;
}
