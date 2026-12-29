// One PE enqueues seeds with CLD_ANYWHERE. When all have run and every PE has
// gone idle, the next PE does the same, and so on. With as many seeds as PEs and every PE a neighbor
// of every other, each wave must put exactly one seed on each PE: a PE that
// wrongly believes an idle neighbor has work keeps seeds for itself. With as
// many seeds as a process has PEs, and other processes, each PE of the process
// that made them must run one. With more seeds, every PE must run some.
//
//   seed_waves <seeds, 0 = number of PEs> <waves> [largest data size] [ms per seed]
#include "converse.h"
#include <cstdlib>
#include <cstring>
#include <vector>

struct Msg {
  CmiMessageHeader header;
  int pe, id, bytes;
  unsigned char data[1];
};

CpvDeclare(int, seedIdx);
CpvDeclare(int, infoIdx);
CpvDeclare(int, ranIdx);
CpvDeclare(int, pingIdx);
CpvDeclare(int, pongIdx);
CpvDeclare(int, exitIdx);
CpvDeclare(int, startIdx);
static int nSeeds = 0, nWaves = 20, nBytes = 0, nMs = 0;
// PE 0 only
static int wave = 0, ranCount = 0, pongs = 0;
static std::vector<int> onPe;

static Msg *make(int handler, int bytes = 0) {
  int size = (int)sizeof(Msg) + bytes;
  Msg *m = (Msg *)CmiAlloc(size);
  m->header.messageSize = size;
  m->pe = CmiMyPe();
  m->id = 0;
  m->bytes = bytes;
  CmiSetHandler(m, handler);
  return m;
}

static void info_fn(void *v, CldPackFn *pfn, int *len, int *queueing,
                    int *priobits, unsigned int **prioptr) {
  static unsigned int prio = 0;
  *pfn = NULL;
  *len = (int)sizeof(Msg) + ((Msg *)v)->bytes;
  *queueing = CQS_QUEUEING_FIFO;
  *priobits = 0;
  *prioptr = &prio;
}

// on PE 0
static void startWave() {
  onPe.assign(CmiNumPes(), 0);
  ranCount = pongs = 0;
  Msg *m = make(CpvAccess(startIdx));
  m->id = nSeeds;
  CmiSyncSendAndFree(wave % CmiNumPes(), sizeof(Msg), m);
}

static void start_handler(void *v) {
  int seeds = ((Msg *)v)->id;
  CmiFree(v);
  for (int i = 0; i < seeds; i++) {
    Msg *m = make(CpvAccess(seedIdx), nBytes ? (i * 997) % nBytes : 0);
    m->id = i;
    memset(m->data, i & 0xff, m->bytes);
    CldEnqueue(CLD_ANYWHERE, m, CpvAccess(infoIdx));
  }
}

static void seed_handler(void *v) {
  Msg *m = (Msg *)v;
  for (int i = 0; i < m->bytes; i++)
    if (m->data[i] != (unsigned char)(m->id & 0xff))
      CmiAbort("seed_waves: seed %d: byte %d is wrong", m->id, i);
  CmiFree(m);
  for (double end = CmiWallTimer() + nMs * 1e-3; nMs > 0 && CmiWallTimer() < end;)
    ;
  CmiSyncSendAndFree(0, sizeof(Msg), make(CpvAccess(ranIdx)));
}

static void startRound();
static void pong();
static void ran_handler(void *v) {
  onPe[((Msg *)v)->pe]++;
  CmiFree(v);
  if (++ranCount == nSeeds) startRound();
}

// A PE answers when it next becomes idle. Its scheduler has then called
// CldTakeSeed with an empty deque, so a status it had to send went before the
// answer, and within a process they arrive in that order, also at the PE that
// starts the next wave. But +randomized_msgq may run the start before a status
// that arrived earlier. So there are two rounds: a PE that is idle in the second
// has run every status sent before the end of the first.
// PE 0 sends itself no message in the rounds: one would wait in its scheduler
// queue and count as load, and a status could tell of it.
static void idle_fn(void *) {
  if (CmiMyPe() == 0) pong();
  else CmiSyncSendAndFree(0, sizeof(Msg), make(CpvAccess(pongIdx)));
}
static void startRound() {
  for (int pe = 1; pe < CmiNumPes(); pe++)
    CmiSyncSendAndFree(pe, sizeof(Msg), make(CpvAccess(pingIdx)));
  CcdCallOnCondition(CcdPROCESSOR_BEGIN_IDLE, (CcdCondFn)idle_fn, NULL);
}
static void ping_handler(void *v) {
  CmiFree(v);
  CcdCallOnCondition(CcdPROCESSOR_BEGIN_IDLE, (CcdCondFn)idle_fn, NULL);
}

static void pong_handler(void *v) {
  CmiFree(v);
  pong();
}
// on PE 0
static void pong() {
  if (++pongs == CmiNumPes()) startRound();
  if (pongs < 2 * CmiNumPes()) return;
  if (strcmp(CldGetStrategy(), "neighborhood") == 0) {
    int home = CmiNodeOf(wave % CmiNumPes());
    bool fits = nSeeds == CmiMyNodeSize() && nSeeds < CmiNumPes();
    for (int p = 0; p < CmiNumPes(); p++)
      if (fits ? onPe[p] != (CmiNodeOf(p) == home)
               : onPe[p] == 0 || (nSeeds == CmiNumPes() && onPe[p] != 1))
        CmiAbort("seed_waves: wave %d: PE %d ran %d of %d seeds", wave, p,
                 onPe[p], nSeeds);
  }
  if (++wave < nWaves) {
    startWave();
    return;
  }
  CmiPrintf("seed_waves: ok, %d waves of %d seeds\n", nWaves, nSeeds);
  CmiSyncBroadcastAllAndFree(sizeof(Msg), make(CpvAccess(exitIdx)));
}

static void exit_handler(void *v) {
  CmiFree(v);
  CsdExitScheduler();
}

static void start(int argc, char **argv) {
  CpvInitialize(int, seedIdx);
  CpvInitialize(int, infoIdx);
  CpvInitialize(int, ranIdx);
  CpvInitialize(int, pingIdx);
  CpvInitialize(int, pongIdx);
  CpvInitialize(int, exitIdx);
  CpvInitialize(int, startIdx);
  CpvAccess(seedIdx) = CmiRegisterHandler(seed_handler);
  CpvAccess(infoIdx) = CldRegisterInfoFn(info_fn);
  CpvAccess(ranIdx) = CmiRegisterHandler(ran_handler);
  CpvAccess(pingIdx) = CmiRegisterHandler(ping_handler);
  CpvAccess(pongIdx) = CmiRegisterHandler(pong_handler);
  CpvAccess(exitIdx) = CmiRegisterHandler(exit_handler);
  CpvAccess(startIdx) = CmiRegisterHandler(start_handler);
  if (CmiMyPe() == 0) {
    if (nSeeds == 0) nSeeds = CmiNumPes();
    startWave();
  }
}

int main(int argc, char **argv) {
  if (argc > 1) nSeeds = atoi(argv[1]);
  if (argc > 2) nWaves = atoi(argv[2]);
  if (argc > 3 && argv[3][0] != '+') {
    nBytes = atoi(argv[3]);
    if (argc > 4 && argv[4][0] != '+') nMs = atoi(argv[4]);
  }
  ConverseInit(argc, argv, start);
  return 0;
}
