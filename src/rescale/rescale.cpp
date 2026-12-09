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
//     still in flight, check that no reduction is open (or postpone), meet at
//     a barrier, and jump back. ConverseInitRescalable then calls the resume
//     hook and ConverseInit again (the survivor pass, convcore.cpp).
//
// This version carries out the no-op rescale only: the membership stays as it
// is and no coordinator is asked. The membership change (coordinator commit,
// departing processes and their drain, backend reconfiguration, newcomers)
// comes next and goes between the flush and the final barrier below.
//
// Exit and the cut. Both are job-wide sequences of the same backend
// collectives (barrier, then an allreduce of kVoteLen longs; LCI matches
// collectives by a per-process sequence number, not by kind). The rule for
// the layer above is that one PE sequences both: it never arms a rescale
// after it has started the exit, and holds an exit request that reaches it
// after the arm until the survivor pass has run the start function. Each
// side refuses locally when it finds the other started on its own process,
// and the allreduce carries a "this process is cutting" vote that ConverseExit
// also casts (as 0), so a job in which some processes cut while others exit
// aborts with that message instead of pairing mismatched collectives.

#include "converse_internal.h"

#if CMK_SHRINK_EXPAND

#include <setjmp.h>

#include "comm_backend/comm_backend.h"
#include "scheduler.h"

int CthIsMainThread(CthThread t); // threads.cpp

bool _Cmi_rescaleMembershipChanged = false;

// The cut's allreduce, and ConverseExit's matching vote (CmiRescaleExitVote).
enum {
  kSent,          // Converse messages sent to another process
  kArrived,       // ... and arrived from one
  kCutting,       // 1 in the cut, 0 in ConverseExit
  kOpenPe,        // open PE reduction slots
  kOpenNode,      // open node reduction slots
  kPeCount,       // PE reduction counter (low bits), and its square
  kPeCountSq,
  kNodeCount,     // node reduction counter (low bits), and its square
  kNodeCountSq,
  kVoteLen
};

namespace {

// The landing point, in ConverseInitRescalable's frame, which stays on the
// stack of the thread that runs rank 0 for as long as the job runs.
jmp_buf g_landing;
CmiRescaleResumeFn g_resumeHook = nullptr;

// The pending rescale, set on every process before the cut. It stays set when
// a cut is postponed.
bool g_pending = false;
// PE 0 has printed the postponement warning for the current request.
bool g_postponeWarned = false;

// How long the flush may go on, once every process is in the cut, without
// finding the job quiet.
const double kFlushLimitSeconds = 120.0;

// Reduction counters enter the allreduce reduced to their low bits, so that
// N times the sum of squares stays within a long. Counters that differ by a
// multiple of 2^20 (a million reductions apart) would look equal.
const long kCounterMask = (1L << 20) - 1;

// Why this run cannot rescale, or nullptr.
const char *refusal(void) {
  if (!_Cmi_rescalable)
    return "this program was not started through ConverseInitRescalable";
  if (CmiIpcRequested())
    return "+ipc: messages through the shared-memory pool are not counted by "
           "the cut";
  if (CsvAccess(coreIpcManager_) != nullptr)
    return "a shared-memory pool is in use (a Charm++ build with "
           "--enable-shmem): its messages are not counted by the cut";
  if (CmiSchedulerIsRandomized())
    return "+randomized_msgq: the cut does not take the randomized pool";
  if (_partitionInfo.numPartitions > 1)
    return "+partitions";
  if (CmiNumNodes() > 1 && !comm_backend::canAllreduce())
    return "this communication backend has no allreduce, which the cut needs "
           "(use the LCI backend)";
  return nullptr;
}

} // namespace

// PE 0 of a rescalable run, at startup: say now, not at the first rescale,
// that this run will be refused one.
void CmiRescaleStartupCheck(void) {
  if (!_Cmi_rescalable || CmiMyPe() != 0 || _Cmi_rescalePass != 0) return;
  const char *why = refusal();
  if (why != nullptr)
    CmiPrintf("Reconverse> Warning: this run cannot rescale: %s. A rescale "
              "request will abort.\n",
              why);
}

void ConverseInitRescalable(int argc, char **argv, CmiStartFn fn) {
  if (CharmLibInterOperate)
    CmiAbort("ConverseInitRescalable: interoperation mode returns from "
             "ConverseInit, so it cannot rescale");
  _Cmi_rescalable = true;
  // ConverseCleanup jumps back here after a rescale; argc, argv and fn are
  // not changed between the setjmp and the jump.
  if (setjmp(g_landing) != 0) {
    if (g_resumeHook != nullptr)
      g_resumeHook(_Cmi_rescalePass);
  }
  ConverseInit(argc, argv, fn, 0, 0);
}

void CmiSetRescaleResumeHook(CmiRescaleResumeFn fn) { g_resumeHook = fn; }

int CmiRescalePass(void) { return _Cmi_rescalePass; }

void CmiRescaleRequest(const char *availVector, int numOldNodes,
                       int targetNumNodes) {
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
  g_postponeWarned = false;
}

// The one place the run is checked: ConverseCleanup does nothing unless this
// set the pending flag.
void CmiSetRescalePending(int pending) {
  if (pending) {
    const char *why = refusal();
    if (why != nullptr)
      CmiAbort("CmiSetRescalePending: this run cannot rescale: %s\n", why);
    if (_Cmi_exitStarted)
      CmiAbort("CmiSetRescalePending: exit has started on this process; a "
               "rescale must not be armed after the exit (see "
               "ConverseCleanup in converse.h)\n");
  }
  g_pending = pending != 0;
}

int CmiRescalePending(void) { return g_pending; }

// ConverseExit's side of the vote (see the top of this file): the same
// allreduce as a round of the cut, with 0 for "cutting".
void CmiRescaleExitVote(void) {
  long v[kVoteLen] = {0};
  comm_backend::allreduceSumLong(v, kVoteLen);
  if (v[kCutting] != 0)
    CmiAbort("ConverseExit: %ld of %d processes took the rescale cut while the "
             "others exited. One PE must sequence exit and rescale: no arm "
             "after the exit started, and no exit until the survivor pass has "
             "run.\n",
             v[kCutting], CmiNumNodes());
}

int ConverseCleanup(void) {
  if (!g_pending) return 0;
  if (_Cmi_exitStarted)
    CmiAbort("ConverseCleanup: exit has started on this process while a "
             "rescale is pending. One PE must sequence exit and rescale.\n");
  // Everything after the jump runs on the thread record of the PE's main
  // thread. A cut taken inside a user-level thread would abandon that
  // thread's stack and leave its record current.
  if (!CthIsMainThread(CthSelf()))
    CmiAbort("ConverseCleanup: a rescale cut must be taken on the PE's main "
             "thread, from a handler the scheduler runs, not inside a "
             "user-level thread\n");

  const int N = CmiNumNodes();
  const int myNode = CmiMyNode();

  // Flush: wait until every Converse message one process sent another has
  // arrived. Completion of a send means it was handed to the network, not
  // that it arrived, so a barrier after flushSends is not enough; instead
  // the job's sent and arrived counts are summed until they agree, the same
  // in two rounds in a row (the second guards the window between a process
  // reading its counts and the sum). No handler runs here. An arrived
  // message is queued; a process that stays keeps it in its queues across
  // the jump, and its scheduler runs it after the survivor pass.
  long v[kVoteLen];
  long prev[2] = {-1, -1};
  double start = -1;
  int round = 0;
  for (;; ++round) {
    comm_backend::flushSends(false);
    comm_backend::barrier();
    CmiRescaleAmCounts(&v[kSent], &v[kArrived]);
    v[kCutting] = 1;
    long pe, node;
    CmiReductionsCutState(&v[kOpenPe], &v[kOpenNode], &pe, &node);
    v[kPeCount] = pe & kCounterMask;
    v[kPeCountSq] = v[kPeCount] * v[kPeCount];
    v[kNodeCount] = node & kCounterMask;
    v[kNodeCountSq] = v[kNodeCount] * v[kNodeCount];
    comm_backend::allreduceSumLong(v, kVoteLen);
    if (v[kCutting] != N)
      CmiAbort("ConverseCleanup: %ld of %d processes took the rescale cut "
               "while the others exited. One PE must sequence exit and "
               "rescale: no arm after the exit started, and no exit until the "
               "survivor pass has run.\n",
               v[kCutting], N);
    // The clock starts once every process is in the cut (the first
    // collective has returned), so a peer still finishing a long handler
    // does not count against the limit.
    if (start < 0) start = CmiWallTimer();
    const bool same = v[kSent] == prev[0] && v[kArrived] == prev[1];
    if (same && v[kSent] == v[kArrived]) break;
    // A message is counted as sent before it can arrive, so more arrivals
    // than sends that stay put mean a message from before an earlier cut, or
    // one sent on a path the counts miss (a thread that is not a PE).
    if (same && v[kArrived] > v[kSent])
      CmiAbort("ConverseCleanup: %ld Converse messages arrived from other "
               "processes and only %ld were sent to them; a message crossed "
               "an earlier cut, or was sent on a path the counts miss\n",
               v[kArrived], v[kSent]);
    prev[0] = v[kSent];
    prev[1] = v[kArrived];
    // Each process tests its own clock; the first to give up ends the job.
    // A wait inside barrier() or allreduceSumLong() is not covered.
    if (CmiWallTimer() - start > kFlushLimitSeconds)
      CmiAbort("ConverseCleanup: the job did not become quiet within %.0f s "
               "(round %d: %ld messages sent between processes, %ld "
               "arrived)\n",
               kFlushLimitSeconds, round, v[kSent], v[kArrived]);
  }

  // A reduction may not cross a cut. Every process sees the same sums, so all
  // take the same decision. Counters are equal everywhere exactly when N
  // times the sum of their squares equals the square of their sum.
  const bool countersDiffer =
      N * v[kPeCountSq] != v[kPeCount] * v[kPeCount] ||
      N * v[kNodeCountSq] != v[kNodeCount] * v[kNodeCount];
  if (v[kOpenPe] != 0 || v[kOpenNode] != 0 || countersDiffer) {
    if (myNode == 0 && !g_postponeWarned) {
      g_postponeWarned = true;
      CmiPrintf("Reconverse> Warning: rescale %d postponed: a reduction is in "
                "progress (open slots: %ld PE, %ld node; reduction counters "
                "%s between processes); it will be retried at the next "
                "rescale point\n",
                _Cmi_rescalePass + 1, v[kOpenPe], v[kOpenNode],
                countersDiffer ? "differ" : "agree");
    }
    return CMI_RESCALE_POSTPONED;
  }

  if (myNode == 0)
    CmiPrintf("Reconverse> Rescale %d: the job was quiet after %d flush "
              "rounds (%.3f ms)\n",
              _Cmi_rescalePass + 1, round + 1,
              (CmiWallTimer() - start) * 1e3);
  CmiRescaleResetAmCounts();

  // The membership change goes here (R2b): the coordinator commit, the exit
  // of departing processes, and the reconfiguration of the backend, which
  // also sets the process's new place in the job for the survivor pass.

  // Every process is through the cut before any starts its survivor pass,
  // and none sends before every process has reset its counts.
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

void ConverseInitRescalable(int argc, char **argv, CmiStartFn fn) {
  ConverseInit(argc, argv, fn, 0, 0);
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

int ConverseCleanup(void) { return 0; }

int CmiRescalePass(void) { return 0; }

void CmiSetRescaleResumeHook(CmiRescaleResumeFn fn) { (void)fn; }

#endif // CMK_SHRINK_EXPAND
