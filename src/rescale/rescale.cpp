// No-restart shrink/expand: the entry point ConverseInitRescalable and the
// rescale cut ConverseCleanup, which jumps back to it. This version carries
// out the no-op rescale only. See doc/internals/rescale.md.

#include "converse_internal.h"

#if CMK_SHRINK_EXPAND

#include <setjmp.h>

#include "comm_backend/comm_backend.h"
#include "scheduler.h"

int CthIsMainThread(CthThread t); // threads.cpp

bool _Cmi_rescaleMembershipChanged = false;

// The entries of the cut's allreduce, and of ConverseExit's vote.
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

// The point in ConverseInitRescalable that the cut jumps back to.
jmp_buf g_landing;
CmiRescaleResumeFn g_resumeHook = nullptr;

// A rescale is pending on this process. It stays set when the cut is postponed.
bool g_pending = false;
// PE 0 has printed the postponement warning for the current request.
bool g_postponeWarned = false;

// How long the flush may run, counted from the end of its first round.
const double kFlushLimitSeconds = 120.0;

// The low 20 bits of a reduction counter enter the allreduce. See
// doc/internals/rescale.md, "Reductions and postponement".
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

// Whether N values with this sum and sum of squares are all equal: they are
// exactly when the sum is N m and the sum of squares is N m^2.
bool allEqual(long sum, long sumSq, long N) {
  if (sum % N != 0) return false;
  const long m = sum / N;
  return sumSq == N * m * m;
}

} // namespace

// PE 0, at startup: prints a warning if this run cannot rescale.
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
  // ConverseCleanup jumps back here after a rescale. argc, argv and fn must
  // not change between the setjmp and the jump.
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

// The only place the refusals are checked. ConverseCleanup does nothing
// unless the pending flag is set.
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

// ConverseExit's part of the cut's allreduce: votes 0 for "cutting". See
// doc/internals/rescale.md, "Exit against the cut".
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
  if (!CthIsMainThread(CthSelf()))
    CmiAbort("ConverseCleanup: a rescale cut must be taken on the PE's main "
             "thread, from a handler the scheduler runs, not inside a "
             "user-level thread\n");

  const int N = CmiNumNodes();
  const int myNode = CmiMyNode();

  // Flush rounds. Each round flushes sends, meets at a barrier and sums the
  // job's sent and arrived counts. The flush ends when the two sums are equal
  // and the same as in the previous round. See doc/internals/rescale.md,
  // "The cut".
  long v[kVoteLen];
  long prev[2] = {-1, -1};
  long mySent = 0, myArrived = 0; // this process's counts in the last round
  double start = -1;
  int round = 0;
  for (;; ++round) {
    comm_backend::flushSends(false);
    comm_backend::barrier();
    CmiRescaleAmCounts(&v[kSent], &v[kArrived]);
    mySent = v[kSent];
    myArrived = v[kArrived];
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
    if (start < 0) start = CmiWallTimer();
    const bool same = v[kSent] == prev[0] && v[kArrived] == prev[1];
    if (same && v[kSent] == v[kArrived]) break;
    if (same && v[kArrived] > v[kSent])
      CmiAbort("ConverseCleanup: %ld Converse messages arrived from other "
               "processes and only %ld were sent to them; a message was sent "
               "on a path the counts miss\n",
               v[kArrived], v[kSent]);
    prev[0] = v[kSent];
    prev[1] = v[kArrived];
    if (CmiWallTimer() - start > kFlushLimitSeconds)
      CmiAbort("ConverseCleanup: the job did not become quiet within %.0f s "
               "(round %d: %ld messages sent between processes, %ld "
               "arrived)\n",
               kFlushLimitSeconds, round, v[kSent], v[kArrived]);
  }

  // Postpone if a reduction slot is open or the counters differ.
  const bool countersDiffer = !allEqual(v[kPeCount], v[kPeCountSq], N) ||
                              !allEqual(v[kNodeCount], v[kNodeCountSq], N);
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
  // Completion callbacks can send and receive during the cut; what they
  // counted after the last read stays for the next cut.
  CmiRescaleSubtractAmCounts(mySent, myArrived);

  // A membership change, not implemented yet, goes here.

  // No process starts its survivor pass until every process has finished the
  // cut.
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
