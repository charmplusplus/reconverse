// Messages that wait on a PE count as its load. PE 1 has as many messages to
// itself as PE 0 creates seeds, all of the same length. PE 1 should run its
// messages, and PE 0 nearly all of the seeds. PE 1 reports its messages only
// after its first seeds, so it is sent half of the seeds, and sends them back.
#include "converse.h"

static const int N = 40;
static const double LENGTH = 2e-3;

struct Msg {
  CmiMessageHeader header;
  int pe;
};

CpvDeclare(int, seedIdx);
CpvDeclare(int, infoIdx);
CpvDeclare(int, workIdx);
CpvDeclare(int, startIdx);
CpvDeclare(int, ranIdx);
CpvDeclare(int, exitIdx);
static int ran = 0, onPe0 = 0; // PE 0 only

static Msg *make(int handler) {
  Msg *m = (Msg *)CmiAlloc(sizeof(Msg));
  m->header.messageSize = sizeof(Msg);
  m->pe = CmiMyPe();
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

static void compute() {
  for (double end = CmiWallTimer() + LENGTH; CmiWallTimer() < end;)
    ;
}
static void work_handler(void *v) {
  CmiFree(v);
  compute();
}
static void seed_handler(void *v) {
  CmiFree(v);
  compute();
  CmiSyncSendAndFree(0, sizeof(Msg), make(CpvAccess(ranIdx)));
}
// on PE 0, when the messages of PE 1 are in its queue
static void start_handler(void *v) {
  CmiFree(v);
  for (int i = 0; i < N; i++)
    CldEnqueue(CLD_ANYWHERE, make(CpvAccess(seedIdx)), CpvAccess(infoIdx));
}
static void ran_handler(void *v) {
  if (((Msg *)v)->pe == 0) onPe0++;
  CmiFree(v);
  if (++ran < N) return;
  if (onPe0 < 7 * N / 8) // 30 of 40 if messages did not count
    CmiAbort("seed_messages: PE 0 ran %d of %d seeds", onPe0, N);
  CmiPrintf("seed_messages: ok, PE 0 ran %d of %d seeds\n", onPe0, N);
  CmiSyncBroadcastAllAndFree(sizeof(Msg), make(CpvAccess(exitIdx)));
}
static void exit_handler(void *v) {
  CmiFree(v);
  CsdExitScheduler();
}

static void start(int, char **) {
  CpvInitialize(int, seedIdx);
  CpvInitialize(int, infoIdx);
  CpvInitialize(int, workIdx);
  CpvInitialize(int, startIdx);
  CpvInitialize(int, ranIdx);
  CpvInitialize(int, exitIdx);
  CpvAccess(seedIdx) = CmiRegisterHandler(seed_handler);
  CpvAccess(infoIdx) = CldRegisterInfoFn(info_fn);
  CpvAccess(workIdx) = CmiRegisterHandler(work_handler);
  CpvAccess(startIdx) = CmiRegisterHandler(start_handler);
  CpvAccess(ranIdx) = CmiRegisterHandler(ran_handler);
  CpvAccess(exitIdx) = CmiRegisterHandler(exit_handler);
  if (CmiNumPes() != 2) CmiAbort("seed_messages: run with 2 PEs");
  if (CmiMyPe() == 1) {
    for (int i = 0; i < N; i++) CsdEnqueue(make(CpvAccess(workIdx)));
    CmiSyncSendAndFree(0, sizeof(Msg), make(CpvAccess(startIdx)));
  }
}

int main(int argc, char **argv) {
  ConverseInit(argc, argv, start);
  return 0;
}
