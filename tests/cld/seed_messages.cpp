// Messages that wait on a PE count as its load, but do not keep seeds from
// other PEs. One PE has messages that enqueue themselves again, so its queue
// keeps its length. PE 0 creates seeds in waves.
//
// default (2 PEs): the busy PE has more messages than there are seeds, so PE 0
//   runs all seeds of each of three waves.
//   1. The busy PE is sent seeds, because it does not count its messages before
//      it has had one, and sends all of them back.
//   2. It first runs many other messages without a seed and goes quiet, but its
//      queue is not empty: it must be sent none.
//   3. Its queue is empty for a while and then full again. As in 1.
// spread: every PE but the busy one must run seeds in each wave after the first.
// phase: one seed on each PE, then a long phase in which every PE sends the next
//   one bursts of messages. Its statuses must not grow with the number of
//   messages (see the statistics).
// none: no seeds at all. No status messages may be sent (see the statistics).
#include "converse.h"
#include <cstring>
#include <vector>

enum { BUSY, DROP, LAST, PHASE };
static const int N = 40;
// The default scheduler comes to the seeds before the queue in 7 of 64
// iterations, and a PE stops counting after it has seen 256 changes.
static const int DRAIN = 8000;
static const int BURST = 32, BURSTS = 1000;
static bool spread = false, none = false, phase = false;

struct Msg {
  CmiMessageHeader header;
  int pe;
  int kind;
};

CpvDeclare(int, seedIdx);
CpvDeclare(int, infoIdx);
CpvDeclare(int, workIdx);
CpvDeclare(int, drainIdx);
CpvDeclare(int, startIdx);
CpvDeclare(int, ranIdx);
CpvDeclare(int, exitIdx);
CpvDeclare(int, pingIdx);
CpvDeclare(int, received); // in the phase
CpvDeclare(int, stop);     // of the messages that enqueue themselves
// PE 0 only
static int ran = 0, wave = 0;
static std::vector<int> onPe;

static int busyPe() { return CmiNumPes() / 2; }

static Msg *make(int handler, int kind = DROP) {
  Msg *m = (Msg *)CmiAlloc(sizeof(Msg));
  m->header.messageSize = sizeof(Msg);
  m->pe = CmiMyPe();
  m->kind = kind;
  CmiSetHandler(m, handler);
  return m;
}
static void sendTo(int pe, int handler) {
  CmiSyncSendAndFree(pe, sizeof(Msg), make(handler));
}
static void exitAll() {
  CmiSyncBroadcastAllAndFree(sizeof(Msg), make(CpvAccess(exitIdx)));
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

// Like Charm++, the receiver puts a message in its scheduler queue first.
static void sendBurst() {
  for (int i = 0; i < BURST; i++)
    CmiSyncSendAndFree((CmiMyPe() + 1) % CmiNumPes(), sizeof(Msg),
                       make(CpvAccess(drainIdx), PHASE));
}
static void work_handler(void *v) {
  int kind = ((Msg *)v)->kind;
  if (kind == BUSY && !CpvAccess(stop)) {
    CsdEnqueue(v);
    return;
  }
  CmiFree(v);
  if (kind == PHASE) {
    if (++CpvAccess(received) % BURST) return;
    if (CpvAccess(received) == BURST * BURSTS) sendTo(0, CpvAccess(ranIdx));
    else sendBurst();
  }
  if (kind == LAST) {
    if (none) exitAll();
    else sendTo(0, CpvAccess(startIdx));
  }
}
static void drain_handler(void *v) {
  if (((Msg *)v)->kind == PHASE) {
    CmiSetHandler(v, CpvAccess(workIdx));
    CsdEnqueue(v);
    return;
  }
  CmiFree(v);
  for (int i = 0; i < DRAIN; i++)
    CsdEnqueue(make(CpvAccess(workIdx), i == DRAIN - 1 ? LAST : DROP));
}

static void fill() {
  for (int i = 0; i < (spread ? 200 : 2 * N); i++)
    CsdEnqueue(make(CpvAccess(workIdx), BUSY));
}
// PE 0 and the busy PE answer each other, while the latter empties its queue and
// the scheduler comes to every source, also to the seeds.
static void ping_handler(void *v) {
  CmiFree(v);
  if (CmiMyPe() == 0) {
    sendTo(busyPe(), CpvAccess(pingIdx));
    return;
  }
  CpvAccess(stop) = 1;
  if (++CpvAccess(received) < 1000) {
    sendTo(0, CpvAccess(pingIdx));
    return;
  }
  CpvAccess(stop) = 0;
  fill();
  sendTo(0, CpvAccess(startIdx));
}
static void start_handler(void *v) {
  CmiFree(v);
  ran = 0;
  onPe.assign(CmiNumPes(), 0);
  for (int i = 0; i < N; i++)
    CldEnqueue(CLD_ANYWHERE, make(CpvAccess(seedIdx)), CpvAccess(infoIdx));
}
static void seed_handler(void *v) {
  CmiFree(v);
  if (phase) return;
  if (spread) // gives the other PEs time to take part
    for (double end = CmiWallTimer() + 5e-3; CmiWallTimer() < end;)
      ;
  sendTo(0, CpvAccess(ranIdx));
}
static void ran_handler(void *v) {
  if (phase) {
    CmiFree(v);
    if (++ran == CmiNumPes()) exitAll();
    return;
  }
  onPe[((Msg *)v)->pe]++;
  CmiFree(v);
  if (++ran < N) return;
  if (!spread && onPe[0] != N)
    CmiAbort("seed_messages: wave %d: PE 0 ran %d of %d seeds", wave, onPe[0], N);
  for (int pe = 1; spread && wave > 0 && pe < CmiNumPes(); pe++)
    if (pe != busyPe() && onPe[pe] == 0)
      CmiAbort("seed_messages: wave %d: idle PE %d ran no seed", wave, pe);
  if (++wave == (spread ? 4 : 3)) {
    CmiPrintf("seed_messages: ok\n");
    exitAll();
  } else if (spread) {
    sendTo(0, CpvAccess(startIdx));
  } else if (wave == 1) {
    sendTo(busyPe(), CpvAccess(drainIdx)); // its last message starts the wave
  } else {
    sendTo(busyPe(), CpvAccess(pingIdx)); // the last one starts the wave
  }
}
static void exit_handler(void *v) {
  CmiFree(v);
  CsdExitScheduler();
}

static void start(int, char **) {
  CpvInitialize(int, seedIdx);
  CpvInitialize(int, infoIdx);
  CpvInitialize(int, workIdx);
  CpvInitialize(int, drainIdx);
  CpvInitialize(int, startIdx);
  CpvInitialize(int, ranIdx);
  CpvInitialize(int, exitIdx);
  CpvAccess(seedIdx) = CmiRegisterHandler(seed_handler);
  CpvAccess(infoIdx) = CldRegisterInfoFn(info_fn);
  CpvAccess(workIdx) = CmiRegisterHandler(work_handler);
  CpvAccess(drainIdx) = CmiRegisterHandler(drain_handler);
  CpvAccess(startIdx) = CmiRegisterHandler(start_handler);
  CpvAccess(ranIdx) = CmiRegisterHandler(ran_handler);
  CpvAccess(exitIdx) = CmiRegisterHandler(exit_handler);
  CpvInitialize(int, pingIdx);
  CpvInitialize(int, received);
  CpvInitialize(int, stop);
  CpvAccess(stop) = 0;
  CpvAccess(pingIdx) = CmiRegisterHandler(ping_handler);
  CpvAccess(received) = 0;
  if (spread || phase ? CmiNumPes() < 4 : CmiNumPes() != 2)
    CmiAbort("seed_messages: run with 2 PEs, or spread and phase with 4 or more");
  if (phase) {
    CldEnqueue(CLD_ANYWHERE, make(CpvAccess(seedIdx)), CpvAccess(infoIdx));
    sendBurst();
  } else if (CmiMyPe() == busyPe()) {
    fill();
    if (none) sendTo(CmiMyPe(), CpvAccess(drainIdx));
    else sendTo(0, CpvAccess(startIdx));
  }
}

int main(int argc, char **argv) {
  spread = argc > 1 && !strcmp(argv[1], "spread");
  none = argc > 1 && !strcmp(argv[1], "none");
  phase = argc > 1 && !strcmp(argv[1], "phase");
  ConverseInit(argc, argv, start);
  return 0;
}
