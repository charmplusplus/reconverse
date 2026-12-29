// A PE that creates all the seeds sends its neighbor the whole deficit in one
// balance check, also when that takes several batches. PE 0 creates N seeds, and
// the first one it runs waits until the other PE has run half of them, so PE 0
// makes no second check before that. Run with 2 PEs in one process and
// +cldBatchMax below N / 2.
#include "converse.h"
#include <atomic>

static const int N = 40;
static std::atomic<int> ranOnOther{0};

struct Msg {
  CmiMessageHeader header;
};

CpvDeclare(int, seedIdx);
CpvDeclare(int, infoIdx);
CpvDeclare(int, exitIdx);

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

static void seed_handler(void *v) {
  static bool first = true; // PE 0 only
  CmiFree(v);
  if (CmiMyPe() != 0) {
    ++ranOnOther;
    return;
  }
  if (!first) return;
  first = false;
  const double limit = CmiWallTimer() + 30;
  while (ranOnOther < N / 2)
    if (CmiWallTimer() > limit)
      CmiAbort("seed_burst: PE 1 ran %d seeds, not %d\n", ranOnOther.load(), N / 2);
  CmiPrintf("seed_burst passed\n");
  CmiSyncBroadcastAllAndFree(sizeof(Msg), (char *)make(CpvAccess(exitIdx)));
}

static void exit_handler(void *v) {
  CmiFree(v);
  CsdExitScheduler();
}

static void start(int, char **) {
  CpvInitialize(int, seedIdx);
  CpvInitialize(int, infoIdx);
  CpvInitialize(int, exitIdx);
  CpvAccess(seedIdx) = CmiRegisterHandler((CmiHandler)seed_handler);
  CpvAccess(infoIdx) = CldRegisterInfoFn(info_fn);
  CpvAccess(exitIdx) = CmiRegisterHandler((CmiHandler)exit_handler);
  if (CmiMyPe() == 0)
    for (int i = 0; i < N; i++)
      CldEnqueue(CLD_ANYWHERE, make(CpvAccess(seedIdx)), CpvAccess(infoIdx));
}

int main(int argc, char **argv) {
  ConverseInit(argc, argv, start, 0, 0);
  return 0;
}
