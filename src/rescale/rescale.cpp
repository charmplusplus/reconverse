// No-restart shrink/expand: the Converse half.
//
// A rescale changes the set of processes of a running job without restarting
// the ones that stay. This file holds the part that does not depend on how
// the membership changes:
//
//   - ConverseInitRescalable, the entry point, which owns the landing point
//     (setjmp) the cut jumps back to, so that Converse can be rescaled and
//     tested without Charm++;
//   - ConverseCleanup, the cut: wait until nothing sent between processes is
//     still in flight, let a process that leaves run what is queued on it,
//     meet at a barrier, and jump back. ConverseInitRescalable then calls the
//     resume hook and ConverseInit again (the survivor pass, convcore.cpp).
//
// This version carries out the no-op rescale only: the membership stays as it
// is and no coordinator is asked. The membership change (coordinator commit,
// departing processes, backend reconfiguration, newcomers) comes next and
// goes between the flush and the final barrier below.

#include "converse_internal.h"

#if CMK_SHRINK_EXPAND

#include <setjmp.h>
#include <vector>

#include "comm_backend/comm_backend.h"
#include "scheduler_take.h"

int CthIsMainThread(CthThread t); // threads.cpp

namespace {

// The landing point, in ConverseInitRescalable's frame, which stays on the
// stack of the thread that runs rank 0 for as long as the job runs.
jmp_buf g_landing;
CmiRescaleResumeFn g_resumeHook = nullptr;

// The pending rescale, set on every process before the cut.
bool g_pending = false;
// One byte per process at the time of the request, nonzero for one that
// stays; empty when every process stays.
std::vector<char> g_availVector;
int g_targetNumNodes = 0;

// +rescale_test_pump: every process runs what is queued on it at the cut, as
// a process that leaves does. A test of the drain while no process can leave.
bool g_pumpAll = false;

// How long the flush may go on without finding the job quiet.
const double kFlushLimitSeconds = 120.0;

// The next message this PE's scheduler would take, from any source, in the
// order the registered scheduler takes them (scheduler_registered.cpp):
// urgent queue, thread queue, node queue, node priority queue, the PE's
// priority queue, task queue.
void *takeNext() {
  void *msg = CmiTakeUrgentQueue();
  if (msg == nullptr) msg = CmiTakeThreadQueue();
  if (msg == nullptr) msg = CmiTakeNodeQueue();
  if (msg == nullptr) msg = CmiTakeNodePrioQueue();
  if (msg == nullptr) msg = CmiTakeThreadPrioQueue();
#if CMK_TASKQUEUE
  if (msg == nullptr) msg = CmiTakeTaskQueue();
#endif
  return msg;
}

// Runs everything queued on this PE, through the scheduler's own take
// functions, until nothing is left; returns the number of messages run. A
// process that leaves calls it in each round of the flush, so that messages
// for objects that moved away are forwarded while every process is still
// reachable; left queued, they would exit with the process.
//
// "Nothing is left" is decided by ticket count, not by the takes coming back
// empty: a push into this PE's thread queue that has returned may not be
// visible yet (queue.h), and size() counts it from the moment its producer
// took a ticket. So a pass ends only when every take returned nothing and
// both of this PE's queues report size() 0; until then it polls again. Only
// the owning PE may call size(), and this runs on it.
long pumpQueues() {
  const int rank = CmiMyRank();
  ConverseQueue<void *> *threadQueue = CmiGetQueue(rank);
  ConverseQueue<void *> *urgentQueue = CmiGetUrgentQueue(rank);
  long ran = 0;
  for (;;) {
    comm_backend::progress();
    CmiSchedulerPollIpc();
    bool took = false;
    for (void *msg = takeNext(); msg != nullptr; msg = takeNext()) {
      CmiHandleMessage(msg);
      ran++;
      took = true;
    }
    if (!took && threadQueue->size() == 0 && urgentQueue->size() == 0)
      return ran;
  }
}

// The cases this version cannot rescale, each refused with its reason rather
// than left to fail later.
void checkRescalable(const char *where) {
  if (!_Cmi_rescalable)
    CmiAbort("%s: this program was not started through "
             "ConverseInitRescalable, so it cannot rescale\n",
             where);
  if (CmiIpcRequested())
    CmiAbort("%s: +ipc and rescale do not go together yet: messages through "
             "the shared-memory pool are not counted by the cut\n",
             where);
  if (CmiSchedulerIsRandomized())
    CmiAbort("%s: +randomized_msgq and rescale do not go together yet: the "
             "cut does not drain the randomized pool\n",
             where);
  if (_partitionInfo.numPartitions > 1)
    CmiAbort("%s: a run with +partitions cannot rescale\n", where);
  if (CmiNumNodes() > 1 && !comm_backend::canAllreduce())
    CmiAbort("%s: this communication backend has no allreduce, which the "
             "rescale cut needs; use the LCI backend\n",
             where);
}

} // namespace

void CmiRescaleInitArgs(char **argv) {
  g_pumpAll = CmiGetArgFlagDesc(
      argv, "+rescale_test_pump",
      "test: at a rescale cut every process runs what is queued on it, as a "
      "process that leaves does");
}

void ConverseInitRescalable(int argc, char **argv, CmiStartFn fn, int usched,
                            int initret) {
  if (initret)
    CmiAbort("ConverseInitRescalable: initret must be 0; the call must not "
             "return while the job runs");
  if (CharmLibInterOperate)
    CmiAbort("ConverseInitRescalable: interoperation mode returns from "
             "ConverseInit, so it cannot rescale");
  _Cmi_rescalable = true;
  // ConverseCleanup jumps back here after a rescale; argc, argv, fn, usched
  // and initret are not changed between the setjmp and the jump.
  if (setjmp(g_landing) != 0) {
    if (g_resumeHook != nullptr)
      g_resumeHook(_Cmi_rescalePass);
  }
  ConverseInit(argc, argv, fn, usched, initret);
}

void CmiSetRescaleResumeHook(CmiRescaleResumeFn fn) { g_resumeHook = fn; }

int CmiRescalePass(void) { return _Cmi_rescalePass; }

void CmiRescaleRequest(const char *availVector, int numOldNodes,
                       int targetNumNodes) {
  checkRescalable("CmiRescaleRequest");
  if (numOldNodes != CmiNumNodes())
    CmiAbort("CmiRescaleRequest: numOldNodes is %d, but the job has %d "
             "processes\n",
             numOldNodes, CmiNumNodes());
  bool allStay = true;
  if (availVector != nullptr)
    for (int i = 0; i < numOldNodes; i++)
      if (!availVector[i]) allStay = false;
  if (!allStay || targetNumNodes != numOldNodes)
    CmiAbort("CmiRescaleRequest: this version carries out only the no-op "
             "rescale (every process stays, %d processes afterwards); "
             "changing the membership is not implemented yet\n",
             numOldNodes);
  if (availVector != nullptr)
    g_availVector.assign(availVector, availVector + numOldNodes);
  else
    g_availVector.clear();
  g_targetNumNodes = targetNumNodes;
}

void CmiSetRescalePending(int pending) {
  if (pending) checkRescalable("CmiSetRescalePending");
  g_pending = pending != 0;
}

int CmiRescalePending(void) { return g_pending; }

void ConverseCleanup(void) {
  if (!g_pending) return;
  // A handler run by the drain below may reach this again (a relayed copy of
  // the message that started the cut, say); the cut already in progress
  // covers it.
  static bool inCut = false;
  if (inCut) return;
  inCut = true;
  checkRescalable("ConverseCleanup");
  // Everything after the jump runs on the thread record of the PE's main
  // thread (CthInit keeps it on the survivor pass). A cut taken inside a
  // user-level thread would abandon that thread's stack and leave its record
  // current.
  if (!CthIsMainThread(CthSelf()))
    CmiAbort("ConverseCleanup: a rescale cut must be taken on the PE's main "
             "thread, from a handler the scheduler runs, not inside a "
             "user-level thread\n");

  const int myNode = CmiMyNode();
  const bool departing =
      !g_availVector.empty() && g_availVector[myNode] == 0;  // not yet
  const bool pump = departing || g_pumpAll;

  // Flush: wait until every Converse message one process sent another has
  // arrived. Completion of a send means it was handed to the network, not
  // that it arrived, so a barrier after flushSends is not enough; instead
  // the job's sent and arrived counts are summed until they agree, with
  // nothing run anywhere, in two rounds in a row (the second guards the
  // window between a process reading its counts and the sum). An arrived
  // message is queued; a process that stays keeps it in its queues across
  // the jump, and its scheduler runs it after the survivor pass. A process
  // that pumps runs what is queued on it, which may send more, so it is
  // counted and the rounds go on.
  {
    long prev[2] = {-1, -1};
    const double start = CmiWallTimer();
    int round = 0;
    for (;; ++round) {
      long ran = pump ? pumpQueues() : 0;
      comm_backend::flushSends(false);
      comm_backend::barrier();
      long v[3];
      CmiRescaleAmCounts(&v[0], &v[1]);
      v[2] = ran;
      comm_backend::allreduceSumLong(v, 3);
      if (v[0] == v[1] && v[2] == 0 && v[0] == prev[0] && v[1] == prev[1])
        break;
      prev[0] = v[0];
      prev[1] = v[1];
      // Every process takes the same decision: v is the same everywhere.
      if (CmiWallTimer() - start > kFlushLimitSeconds)
        CmiAbort("ConverseCleanup: the job did not become quiet within %.0f "
                 "s (round %d: %ld messages sent between processes, %ld "
                 "arrived, %ld run at the cut)\n",
                 kFlushLimitSeconds, round, v[0], v[1], v[2]);
    }
    if (myNode == 0)
      CmiPrintf("Reconverse> Rescale %d: the job was quiet after %d flush "
                "rounds (%.3f ms)\n",
                _Cmi_rescalePass + 1, round + 1,
                (CmiWallTimer() - start) * 1e3);
    CmiRescaleResetAmCounts();
  }

  // The membership change goes here (R2b): the coordinator commit, the exit
  // of departing processes, and the reconfiguration of the backend, which
  // also sets the process's new place in the job for the survivor pass.

  // Every process is through the cut before any starts its survivor pass.
  comm_backend::barrier();

  g_pending = false;
  inCut = false;
  _Cmi_rescalePass++;
  longjmp(g_landing, 1);
}

#else // !CMK_SHRINK_EXPAND

static void notBuilt(const char *where) {
  CmiAbort("%s: this Reconverse was built without RECONVERSE_SHRINK_EXPAND, "
           "so it cannot rescale\n",
           where);
}

void ConverseInitRescalable(int argc, char **argv, CmiStartFn fn, int usched,
                            int initret) {
  ConverseInit(argc, argv, fn, usched, initret);
}

void CmiRescaleRequest(const char *availVector, int numOldNodes,
                       int targetNumNodes) {
  (void)availVector;
  (void)numOldNodes;
  (void)targetNumNodes;
  notBuilt("CmiRescaleRequest");
}

void CmiSetRescalePending(int pending) {
  if (pending) notBuilt("CmiSetRescalePending");
}

int CmiRescalePending(void) { return 0; }

void ConverseCleanup(void) {}

int CmiRescalePass(void) { return 0; }

void CmiSetRescaleResumeHook(CmiRescaleResumeFn fn) { (void)fn; }

#endif // CMK_SHRINK_EXPAND
