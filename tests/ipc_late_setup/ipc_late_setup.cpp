/* ipc_late_setup: the processes of one host call CmiMakeIpcManager one after
 * another, each only after the previous one has returned from its own call
 * (reconverse #408).
 *
 * A setup message names a manager by key, and its handler looks the manager
 * up in the process that receives it. The start of setup must therefore wait
 * until every process on the host has registered that key. Here process k
 * calls CmiMakeIpcManager only after process k-1 has returned from its call
 * (or k+1, with -reverse) and after rank 0 of process k has made -rounds round
 * trips with the host's first PE, which sends every setup message of the
 * first process. Every step is ordered by a message; nothing waits on a timer.
 *
 *   forward (default): the host's first process calls first, so its setup
 *     messages can reach processes that have not called yet.
 *   -reverse: the first process calls last, so the others' "registered"
 *     messages reach it before it has a manager.
 *
 * Every PE reports to PE 0 when its CmiMakeIpcManager thread wakes. Then rank
 * 0 of each process, one process at a time, allocates and frees a block in
 * every other process's segment, which must succeed at once: a process wakes
 * only after its own segment is initialized and every segment is mapped.
 *
 * Run without +ipc: with it, the pool is built at startup and
 * CmiMakeIpcManager returns that pool. That startup path always uses POSIX
 * shm here; xpmem is reachable only through +ipcmode xpmem at startup.
 */
#include <converse.h>
#include <stdio.h>

struct PlainMsg {
  CmiMessageHeader header;
};

struct PeMsg {
  CmiMessageHeader header;
  int pe;
};

CpvDeclare(int, startHIdx);
CpvDeclare(int, goHIdx);
CpvDeclare(int, pingHIdx);
CpvDeclare(int, pongHIdx);
CpvDeclare(int, wokeHIdx);
CpvDeclare(int, checkHIdx);
CpvDeclare(int, checkedHIdx);
CpvDeclare(int, exitHIdx);
CpvDeclare(int, reverse);   // -reverse given
CpvDeclare(int, rounds);    // -rounds N (default 2)
CpvDeclare(int, pongsLeft); // rank 0 of a process waiting to call
CpvDeclare(int, woken);     // PE 0
CpvDeclare(int, checked);   // PE 0: processes that passed the block check

// Written and read by rank 0 of this process only.
static CmiIpcManager *manager_ = nullptr;

static void sendPlain(int pe, int handler) {
  PlainMsg *msg = (PlainMsg *)CmiAlloc(sizeof(PlainMsg));
  CmiSetHandler(msg, handler);
  CmiSyncSendAndFree(pe, sizeof(PlainMsg), (char *)msg);
}

static void sendPe(int pe, int handler, int from) {
  PeMsg *msg = (PeMsg *)CmiAlloc(sizeof(PeMsg));
  CmiSetHandler(msg, handler);
  msg->pe = from;
  CmiSyncSendAndFree(pe, sizeof(PeMsg), (char *)msg);
}

static int hostFirstPe() {
  return CmiGetFirstPeOnPhysicalNode(CmiPhysicalNodeID(CmiMyPe()));
}

static int firstProc() { return CpvAccess(reverse) ? CmiNumNodes() - 1 : 0; }

// The process that calls after this one, or -1 if this one is the last.
static int nextProc() {
  int n = CpvAccess(reverse) ? CmiMyNode() - 1 : CmiMyNode() + 1;
  return (n >= 0 && n < CmiNumNodes()) ? n : -1;
}

static void setupThread(void *) {
  CmiIpcManager *m = CmiMakeIpcManager(CthSelf());
  if (CmiMyRank() == 0) {
    manager_ = m;
    // This process has returned from its call; let the next one call. Sent
    // before suspending: this thread wakes only once every process on the
    // host has called, so a go-ahead sent after waking would never be sent.
    int next = nextProc();
    if (next >= 0)
      sendPlain(CmiNodeFirst(next), CpvAccess(goHIdx));
  }
  CthSuspend(); // woken once setup of the host's pool has finished
  sendPlain(0, CpvAccess(wokeHIdx));
}

static void startHandler(void *msg) {
  CmiFree(msg);
  CthAwaken(CthCreate(setupThread, nullptr, 0));
}

// Rank 0 of the next process: first make the round trips with the host's
// first PE, so that any setup message that PE sent before them has arrived.
static void goHandler(void *msg) {
  CmiFree(msg);
  CpvAccess(pongsLeft) = CpvAccess(rounds);
  sendPe(hostFirstPe(), CpvAccess(pingHIdx), CmiMyPe());
}

static void pingHandler(void *msg) {
  int from = ((PeMsg *)msg)->pe;
  CmiFree(msg);
  sendPlain(from, CpvAccess(pongHIdx));
}

static void pongHandler(void *msg) {
  CmiFree(msg);
  if (--CpvAccess(pongsLeft) > 0) {
    sendPe(hostFirstPe(), CpvAccess(pingHIdx), CmiMyPe());
    return;
  }
  for (int r = 0; r < CmiMyNodeSize(); ++r)
    sendPlain(CmiNodeFirst(CmiMyNode()) + r, CpvAccess(startHIdx));
}

static void wokeHandler(void *msg) {
  CmiFree(msg);
  if (++CpvAccess(woken) < CmiNumPes())
    return;
  CmiPrintf("ipc_late_setup: every PE woke from CmiMakeIpcManager\n");
  sendPlain(CmiNodeFirst(0), CpvAccess(checkHIdx));
}

// Rank 0 of one process at a time, so no other allocator contends.
static void checkHandler(void *msg) {
  CmiFree(msg);
  for (int p = 0; p < CmiNumNodes(); ++p) {
    std::pair<CmiIpcBlock *, CmiIpcAllocStatus> res =
        CmiAllocIpcBlock(manager_, p, 64);
    CmiIpcAllocStatus want =
        p == CmiMyNode() ? CMI_IPC_REMOTE_DESTINATION : CMI_IPC_SUCCESS;
    if (res.second != want)
      CmiAbort("process %d: a block in process %d's segment gave status %d, "
               "expected %d\n",
               CmiMyNode(), p, (int)res.second, (int)want);
    if (res.first != nullptr)
      CmiFreeIpcBlock(manager_, res.first);
  }
  sendPlain(0, CpvAccess(checkedHIdx));
}

static void checkedHandler(void *msg) {
  CmiFree(msg);
  if (++CpvAccess(checked) < CmiNumNodes()) {
    sendPlain(CmiNodeFirst(CpvAccess(checked)), CpvAccess(checkHIdx));
    return;
  }
  CmiPrintf("ipc_late_setup: every process allocated a block in every other "
            "process's segment\nipc_late_setup: passed\n");
  PlainMsg *bmsg = (PlainMsg *)CmiAlloc(sizeof(PlainMsg));
  CmiSetHandler(bmsg, CpvAccess(exitHIdx));
  CmiSyncBroadcastAllAndFree(sizeof(PlainMsg), (char *)bmsg);
}

static void exitHandler(void *msg) {
  CmiFree(msg);
  CsdExitScheduler();
}

#define REGISTER(var, fn)                                                      \
  do {                                                                         \
    CpvInitialize(int, var);                                                   \
    CpvAccess(var) = CmiRegisterHandler((CmiHandler)fn);                       \
  } while (0)

static void lateSetupInit(int argc, char **argv) {
  CpvInitialize(int, reverse);
  CpvAccess(reverse) = CmiGetArgFlagDesc(
      argv, "-reverse", "the host's first process calls CmiMakeIpcManager last");
  CpvInitialize(int, rounds);
  CpvAccess(rounds) = 2;
  CmiGetArgIntDesc(argv, "-rounds", &CpvAccess(rounds),
                   "round trips with the host's first PE before each call");
  if (CpvAccess(rounds) < 1)
    CpvAccess(rounds) = 1;
  CpvInitialize(int, pongsLeft);
  CpvInitialize(int, woken);
  CpvAccess(woken) = 0;
  CpvInitialize(int, checked);
  CpvAccess(checked) = 0;

  REGISTER(startHIdx, startHandler);
  REGISTER(goHIdx, goHandler);
  REGISTER(pingHIdx, pingHandler);
  REGISTER(pongHIdx, pongHandler);
  REGISTER(wokeHIdx, wokeHandler);
  REGISTER(checkHIdx, checkHandler);
  REGISTER(checkedHIdx, checkedHandler);
  REGISTER(exitHIdx, exitHandler);

  // What Charm++'s init does before it builds the pool.
  CmiInitCPUTopology(argv);
  CmiIpcInit(argv);

  if (CmiNumNodes() < 2)
    CmiAbort("ipc_late_setup needs at least 2 processes on one host\n");
  for (int p = 0; p < CmiNumNodes(); ++p)
    if (CmiPhysicalNodeID(CmiNodeFirst(p)) != CmiPhysicalNodeID(0))
      CmiAbort("ipc_late_setup: process %d is on another host; every process "
               "must share one host\n",
               p);

  if (CmiMyPe() == 0)
    CmiPrintf("ipc_late_setup: %d processes on one host call "
              "CmiMakeIpcManager in turn, %s, each after the previous one "
              "returned and %d round trip(s) with the host's first PE\n",
              CmiNumNodes(),
              CpvAccess(reverse) ? "the first process last"
                                 : "the first process first",
              CpvAccess(rounds));
  if (CmiMyNode() == firstProc())
    sendPlain(CmiMyPe(), CpvAccess(startHIdx));
}

int main(int argc, char **argv) { ConverseInit(argc, argv, lateSetupInit); }
