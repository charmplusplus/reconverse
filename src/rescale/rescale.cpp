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
//     still in flight, meet at a barrier, and jump back. ConverseInitRescalable then calls the
//     resume hook and ConverseInit again (the survivor pass, convcore.cpp).
//
// This version carries out the no-op rescale only: the membership stays as it
// is and no coordinator is asked. The membership change (coordinator commit,
// departing processes and their drain, backend reconfiguration, newcomers)
// comes next and goes between the flush and the final barrier below.

#include "converse_internal.h"

#if CMK_SHRINK_EXPAND

#include <setjmp.h>

#include "comm_backend/comm_backend.h"
#include "scheduler.h"

int CthIsMainThread(CthThread t); // threads.cpp

namespace {

// The landing point, in ConverseInitRescalable's frame, which stays on the
// stack of the thread that runs rank 0 for as long as the job runs.
jmp_buf g_landing;
CmiRescaleResumeFn g_resumeHook = nullptr;

// The pending rescale, set on every process before the cut.
bool g_pending = false;

// How long the flush may go on without finding the job quiet.
const double kFlushLimitSeconds = 120.0;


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
}

void CmiSetRescalePending(int pending) {
  if (pending) checkRescalable("CmiSetRescalePending");
  g_pending = pending != 0;
}

int CmiRescalePending(void) { return g_pending; }

void ConverseCleanup(void) {
  if (!g_pending) return;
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

  // Flush: wait until every Converse message one process sent another has
  // arrived. Completion of a send means it was handed to the network, not
  // that it arrived, so a barrier after flushSends is not enough; instead
  // the job's sent and arrived counts are summed until they agree, with
  // in two rounds in a row (the second guards the window between a process
  // reading its counts and the sum). No handler runs here. An arrived
  // message is queued; a process that stays keeps it in its queues across
  // the jump, and its scheduler runs it after the survivor pass.
  {
    long prev[2] = {-1, -1};
    const double start = CmiWallTimer();
    int round = 0;
    for (;; ++round) {
      comm_backend::flushSends(false);
      comm_backend::barrier();
      long v[2];
      CmiRescaleAmCounts(&v[0], &v[1]);
      comm_backend::allreduceSumLong(v, 2);
      if (v[0] == v[1] && v[0] == prev[0] && v[1] == prev[1])
        break;
      prev[0] = v[0];
      prev[1] = v[1];
      // Every process takes the same decision: v is the same everywhere.
      if (CmiWallTimer() - start > kFlushLimitSeconds)
        CmiAbort("ConverseCleanup: the job did not become quiet within %.0f "
                 "s (round %d: %ld messages sent between processes, %ld "
                 "arrived)\n",
                 kFlushLimitSeconds, round, v[0], v[1]);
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
