// No-op rescales during a counted ring.
//
//   reconverse_rescale_noop [tokens [hops [rescales]]] [mode] +pe <processes>
//
// One PE per process. `tokens` tokens circulate. Token t starts on PE t % P
// and makes `hops` hops, each to the next PE. While they circulate, PE 0
// starts `rescales` no-op rescales, one after another. For each, PE 0 sends an
// arm message to the other PEs and runs the arm action itself. The arm action
// requests the rescale, sets it pending, sends probes, sets a timer and calls
// ConverseCleanup.
//
// Every PE checks the following and reports to PE 0 at the end:
// - each token reaches each of its hops once and in order, and the PE sees
//   every hop it should;
// - CmiWallTimer never goes backwards;
// - CmiInitTime, the PE count, the first pass's handler indices and the
//   topology answers (CmiNumPhysicalNodes, CmiPhysicalNodeID of every PE,
//   CmiPhysicalRank) do not change;
// - a Cpv variable set on the first pass keeps its value;
// - the resume hook ran once per rescale, with the pass about to start;
// - probes. Each message carries the pass it was sent in. Before each rescale
//   point a PE sends one probe into each local queue (its own queue, the
//   urgent queue, the node queue, the node priority queue), one to each
//   neighbour, and one that is forwarded 2P times. Each local probe runs once
//   per rescale, after its rescale point, and may run after a later one: the
//   scheduler serves the thread queue, where tokens and the next arm message
//   land, before the priority and node queues. Neighbour and forwarded probes run
//   once per PE and rescale. With P > 1, at least one neighbour probe per
//   rescale runs after the rescale point;
// - a timer set just before each rescale point fires once, after it.
// PE 0 prints "rescale_noop: PASS". Rank 0 of each process prints
// "rescale_noop: exit hook, status S, pass N" from the exit hook, which
// ConverseExit calls after its exit vote and the node teardown.
//
// Modes (at most one):
//   -reduce            every PE contributes to a CmiReduce just before the
//                      rescale point. With P > 1 each rescale point is
//                      postponed once, and PE 0 retries it when the
//                      reduction's result arrives.
//   -pointcheck        a check registered with CmiRescaleSetPointCheck. On
//                      the last PE it reports an OPEN entry on the first
//                      attempt of each rescale and an unequal PAIR on the
//                      second, so every rescale is postponed twice and then
//                      carried out. Each PE retries from a message to
//                      itself.
//   -seeds             PE 0 creates a seed (CLD_ANYWHERE) for every token hop
//                      it sees. Each seed must run once, on any PE, and at
//                      least one must wait or travel across a rescale point.
// Expected to abort, each with its own message (see CMakeLists.txt):
//   -wrongreg          the survivor pass registers a different first handler
//   -skipreg           the survivor pass skips its last registration
//   -exitwhilepending  PE 0 calls CmiExit with the rescale pending
//   -armInThread       the rescale point is called from a user-level thread
//   -armInCcd          the rescale point is called from a one-shot Ccd
//                      callback
//                      (CcdPROCESSOR_BEGIN_IDLE)
//   -latereg           the first pass registers a handler after its start
//                      function (in the arm action), and each survivor pass
//                      registers one more handler in its start function than
//                      the first pass did; that one must be appended, after
//                      the late one, without an abort
//   -keep              each survivor pass keeps the first pass's
//                      registrations with CmiRescaleKeepHandlers instead of
//                      repeating them: one registration made before the
//                      topology calls, which replay their own, and the rest
//                      after them. Then it registers one new handler, which
//                      must be appended, and keeps all that remain and 0
//                      registrations, which must keep nothing. The resume
//                      hook repoints the kept slot of the first registration
//                      with CmiNumberHandler; a message the survivor pass
//                      sends to that slot must run the new function, which
//                      points the slot back. A PE's arm action waits until
//                      that message has run
//   -pointInStart      the rescale point is called from a handler that
//                      CsdSchedulePoll runs inside the first pass's start
//                      function
//   -exitrace          (P >= 2) the last PE exits while the others are at
//                      the rescale point
//   -plainInit         main starts the run with ConverseInit, not
//                      ConverseInitRescalable; CmiSetRescalePending(1)
//                      aborts
//
// PE 0 prints CmiRescaleRefusal() at the start of the first pass ("NULL" when
// the run can rescale). A survivor pass fails if it is not NULL.

#include "converse.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vector>

namespace {

enum { kSelf, kUrgent, kNode, kNodePrio, kLeft, kRight, kFwd, kKinds };
const char *kKindName[kKinds] = {"self",     "urgent", "node", "nodeprio",
                                 "left",     "right",  "fwd"};
const int kLocalKinds = kLeft; // kSelf .. kNodePrio

struct TokenMsg {
  CmiMessageHeader header;
  int sentPass;
  int token;
  int hop;
};

struct ProbeMsg {
  CmiMessageHeader header;
  int sentPass;
  int kind;
  int fwd;
};

struct SeedMsg {
  CmiMessageHeader header;
  int pass; // the pass it was created in
  int tag;  // token * hops + hop
  int crossed;
};

struct ArmMsg {
  CmiMessageHeader header;
  int pass; // the pass the rescale ends; the survivor pass is pass + 1
};

struct RedMsg {
  CmiMessageHeader header;
  int pass;
  int count;
  int mixed;
};

struct NoteMsg {
  CmiMessageHeader header;
  int kind; // kReady, kDone or kStats
  int pe;
  int pass;
  long received;
  long expected;
  int errors;
  int postponed;
  int timerRuns;
  long crossedTokens;
  double pointMs;
  long runs[kKinds];
  long afterPoint[kKinds];
};

enum { kReady, kDone, kStats };
enum { kMaxRescales = 16 };
enum { kHandlers = 8 };

enum Mode { kPlain, kReduce, kPointCheck, kWrongReg, kSkipReg,
            kExitWhilePending, kArmInThread, kArmInCcd, kPointInStart,
            kLateReg, kExitRace, kKeep, kSeeds };

// -keep: the index of the first pass's first registration, -1 otherwise
int g_keptH = -1;
void repointHandler(void *vmsg);

// The resume hook's calls and the last pass it was given.
int g_hookCalls = 0;
int g_hookPass = -1;
void resumeHook(int pass) {
  g_hookCalls++;
  g_hookPass = pass;
  // -keep: the survivor pass keeps this slot with the repoint
  if (g_keptH >= 0) CmiNumberHandler(g_keptH, repointHandler);
}

// Per-PE state, kept in a Cpv variable.
struct PeState {
  int tokens = 0, hops = 0, rescales = 0;
  Mode mode = kPlain;
  std::vector<int> lastHop; // per token, -1 before its first hop here
  long received = 0, expected = 0;
  int errors = 0;
  double lastTime = 0;   // the latest CmiWallTimer reading
  double initTime = 0;   // CmiInitTime on the first pass
  double armTime = 0;    // CmiWallTimer at the last arm
  double maxPointMs = 0; // longest arm-to-resume time
  int handlers[kHandlers] = {0}; // first-pass indices
  int numPes = 0;
  int physNodes = 0, physRank = 0;
  std::vector<int> physNodeOf;
  bool doneSent = false;
  int postponed = 0;
  int attempt = 0; // ConverseCleanup calls in the current rescale
  int timerRuns = 0;
  int lateH = -1; // -latereg: the index the first pass's late handler got
  int repointRuns = 0; // -keep: messages to g_keptH that ran repointHandler
  int keptRuns = 0;    // -keep: messages to g_keptH that ran either function
  bool armDeferred = false; // -keep: an arm waits for this pass's message
  long crossedTokens = 0;
  long runs[kKinds] = {0};
  long afterPoint[kKinds] = {0};
  // PE 0 only
  int lastArmed = 0;     // rescales armed so far
  int ready[kMaxRescales + 1] = {0};
  int doneCount = 0;
  int redDone = 0;
  bool collecting = false;
  int stats = 0;
  int statErrors = 0;
  std::vector<char> seedRan; // -seeds, per tag
  long seedsDone = 0, seedsCrossed = 0;
  double statPointMs = 0;
  long sumRuns[kKinds] = {0};
  long sumAfterPoint[kKinds] = {0};
};
CpvDeclare(PeState *, st);

int tokenH, armH, noteH, collectH, probeH, redResultH, retryH, stopH;
int seedH, seedDoneH, seedInfoH; // -seeds

void fail(PeState *s, const char *what, int a, int b) {
  s->errors++;
  if (s->errors <= 10)
    CmiPrintf("rescale_noop: PE %d: %s (%d, %d)\n", CmiMyPe(), what, a, b);
}

void checkTime(PeState *s) {
  double t = CmiWallTimer();
  if (t < s->lastTime) fail(s, "CmiWallTimer went backwards", 0, 0);
  s->lastTime = t;
}

void sendNote(int kind, PeState *s) {
  NoteMsg *m = (NoteMsg *)CmiAlloc(sizeof(NoteMsg));
  memset((char *)m + sizeof(CmiMessageHeader), 0,
         sizeof(NoteMsg) - sizeof(CmiMessageHeader));
  CmiSetHandler(m, noteH);
  m->kind = kind;
  m->pe = CmiMyPe();
  m->pass = CmiRescalePass();
  m->received = s->received;
  m->expected = s->expected;
  m->errors = s->errors;
  m->postponed = s->postponed;
  m->timerRuns = s->timerRuns;
  m->crossedTokens = s->crossedTokens;
  m->pointMs = s->maxPointMs;
  for (int k = 0; k < kKinds; k++) {
    m->runs[k] = s->runs[k];
    m->afterPoint[k] = s->afterPoint[k];
  }
  CmiSyncSendAndFree(0, sizeof(NoteMsg), m);
}

void sendProbe(int kind, int dest) {
  ProbeMsg *m = (ProbeMsg *)CmiAlloc(sizeof(ProbeMsg));
  CmiSetHandler(m, probeH);
  m->sentPass = CmiRescalePass();
  m->kind = kind;
  m->fwd = kind == kFwd ? 2 * CmiNumPes() : 0;
  switch (kind) {
  case kSelf: CmiSyncSendAndFree(CmiMyPe(), sizeof(ProbeMsg), m); break;
  case kUrgent: CmiSyncSendAndFreeUrgent(CmiMyPe(), sizeof(ProbeMsg), m); break;
  case kNode: CmiSyncNodeSendAndFree(CmiMyNode(), sizeof(ProbeMsg), m); break;
  case kNodePrio: CsdNodeEnqueueGeneral(m, CQS_QUEUEING_FIFO, 0, NULL); break;
  default: CmiSyncSendAndFree(dest, sizeof(ProbeMsg), m);
  }
}

void probeHandler(void *vmsg) {
  PeState *s = CpvAccess(st);
  ProbeMsg *m = (ProbeMsg *)vmsg;
  if (m->sentPass > CmiRescalePass())
    fail(s, "probe from a later pass", m->sentPass, CmiRescalePass());
  if (m->kind == kFwd && m->fwd > 0) {
    m->fwd--;
    m->sentPass = CmiRescalePass();
    CmiSyncSendAndFree((CmiMyPe() + 1) % CmiNumPes(), sizeof(ProbeMsg), m);
    return;
  }
  s->runs[m->kind]++;
  if (m->sentPass < CmiRescalePass()) s->afterPoint[m->kind]++;
  CmiFree(m);
}

void timerFn(void *arg, double) {
  PeState *s = CpvAccess(st);
  // set on pass `arg` just before its rescale point; it must fire after it
  if ((int)(intptr_t)arg >= CmiRescalePass())
    fail(s, "timer fired before its rescale point", (int)(intptr_t)arg,
         CmiRescalePass());
  s->timerRuns++;
}

void *mergeRed(int *size, void *local, void **remote, int n) {
  RedMsg *l = (RedMsg *)local;
  for (int i = 0; i < n; i++) {
    RedMsg *r = (RedMsg *)remote[i];
    if (r->pass != l->pass || r->mixed) l->mixed = 1;
    l->count += r->count;
  }
  return l;
}

// -pointcheck: the last PE reports an open entry on attempt 1 and an unequal
// pair on attempt 2.
void pointCheck(long *v) {
  PeState *s = CpvAccess(st);
  const bool last = CmiMyPe() == CmiNumPes() - 1;
  v[0] = last && s->attempt == 1; // test-open
  v[1] = last && s->attempt == 2; // test-pair, sent
  v[2] = 0;                       // test-pair, done
}

// Calls the rescale point and counts a postponement. Any other return is an
// error.
void rescalePoint(PeState *s) {
  s->attempt++;
  if (ConverseCleanup() == CMI_RESCALE_POSTPONED) {
    s->postponed++;
    if (s->mode == kPointCheck) {
      CmiMessageHeader *r =
          (CmiMessageHeader *)CmiAlloc(sizeof(CmiMessageHeader));
      CmiSetHandler(r, retryH);
      CmiSyncSendAndFree(CmiMyPe(), sizeof(CmiMessageHeader), r);
    }
    return;
  }
  fail(s, "ConverseCleanup returned without postponing", 0, 0);
}

// -latereg: registered only to take a handler index; never sent to
void lateHandler(void *vmsg) {
  CmiFree(vmsg);
  CmiAbort("rescale_noop: lateHandler ran\n");
}
void extraHandler(void *vmsg) {
  CmiFree(vmsg);
  CmiAbort("rescale_noop: extraHandler ran\n");
}

// -keep: the function the first pass registers at g_keptH, and the one the
// resume hook points that slot at. The message carries the pass it was sent
// in.
struct KeptMsg {
  CmiMessageHeader header;
  int pass;
};
void armAction(void *);
// -keep: counts a message to g_keptH and runs an arm action deferred until it
void keptRan(PeState *s) {
  s->keptRuns++;
  if (s->armDeferred) {
    s->armDeferred = false;
    armAction(NULL);
  }
}
void keptHandler(void *vmsg) {
  KeptMsg *m = (KeptMsg *)vmsg;
  PeState *s = CpvAccess(st);
  fail(s, "-keep: the kept slot ran its first function, not the "
          "resume hook's repoint",
       m->pass, CmiRescalePass());
  CmiFree(vmsg);
  keptRan(s);
}
void repointHandler(void *vmsg) {
  KeptMsg *m = (KeptMsg *)vmsg;
  PeState *s = CpvAccess(st);
  if (m->pass != CmiRescalePass())
    fail(s, "-keep: repoint message from another pass", m->pass,
         CmiRescalePass());
  s->repointRuns++;
  CmiNumberHandler(g_keptH, keptHandler);
  CmiFree(vmsg);
  keptRan(s);
}

void armAction(void *) {
  PeState *s = CpvAccess(st);
  // -keep: this pass's message to g_keptH has not run yet; keptRan runs the
  // arm action after it
  if (s->mode == kKeep && s->keptRuns < CmiRescalePass()) {
    s->armDeferred = true;
    return;
  }
  if (s->mode == kLateReg && CmiRescalePass() == 0)
    s->lateH = CmiRegisterHandler(lateHandler);
  s->armTime = CmiWallTimer();
  s->attempt = 0;
  CmiRescaleRequest(NULL, CmiNumNodes(), CmiNumNodes());
  CmiSetRescalePending(1);
  if (s->mode == kExitWhilePending) {
    if (CmiMyPe() == 0) CmiExit(0); // CmiExitHandler must refuse
    return;
  }
  if (s->mode == kReduce) {
    // open at PE 0, the root, until PE 0 runs the other contributions after
    // its ConverseCleanup returns
    RedMsg *r = (RedMsg *)CmiAlloc(sizeof(RedMsg));
    CmiSetHandler(r, redResultH);
    r->pass = CmiRescalePass();
    r->count = 1;
    r->mixed = 0;
    CmiReduce(r, sizeof(RedMsg), mergeRed);
  } else if (s->mode != kPointCheck) {
    // (-pointcheck sends no probes: a local probe could run between attempts)
    const int P = CmiNumPes(), me = CmiMyPe();
    for (int k = kSelf; k < kLocalKinds; k++) sendProbe(k, me);
    sendProbe(kLeft, (me + P - 1) % P);
    sendProbe(kRight, (me + 1) % P);
    sendProbe(kFwd, (me + 1) % P);
    CcdCallFnAfter(timerFn, (void *)(intptr_t)CmiRescalePass(), 1.0);
  }
  rescalePoint(s);
}

void armHandler(void *vmsg) {
  PeState *s = CpvAccess(st);
  checkTime(s);
  ArmMsg *m = (ArmMsg *)vmsg;
  if (m->pass != CmiRescalePass())
    fail(s, "arm message for another pass", m->pass, CmiRescalePass());
  CmiFree(m);
  if (s->mode == kArmInThread) {
    CthAwaken(CthCreate((CthVoidFn)armAction, NULL, 0));
    return;
  }
  if (s->mode == kArmInCcd) {
    CcdCallOnCondition(CcdPROCESSOR_BEGIN_IDLE, armAction, NULL);
    return;
  }
  armAction(NULL);
}

void stopHandler(void *vmsg) {
  CmiFree(vmsg);
  CsdExitScheduler(); // this process exits while the others are at the point
}

// PE 0: starts rescale k (k = 0, 1, ...) once every PE has finished pass k's
// start function and PE 0 has received its share of the hops. PE 0 runs its
// own arm action in this handler, after sending the arm messages.
void maybeArm(PeState *s) {
  const int pass = CmiRescalePass();
  if (CmiMyPe() != 0 || s->lastArmed >= s->rescales || s->lastArmed != pass)
    return;
  if (s->ready[pass] < CmiNumPes()) return;
  const long threshold = s->expected * (pass + 1) / (s->rescales + 2);
  if (s->received < threshold) return;
  s->lastArmed = pass + 1;
  const int P = CmiNumPes();
  const int armed = s->mode == kExitRace ? P - 1 : P;
  for (int pe = 1; pe < armed; pe++) {
    ArmMsg *m = (ArmMsg *)CmiAlloc(sizeof(ArmMsg));
    CmiSetHandler(m, armH);
    m->pass = pass;
    CmiSyncSendAndFree(pe, sizeof(ArmMsg), m);
  }
  if (armed < P) {
    CmiMessageHeader *m = (CmiMessageHeader *)CmiAlloc(sizeof(CmiMessageHeader));
    CmiSetHandler(m, stopH);
    CmiSyncSendAndFree(P - 1, sizeof(CmiMessageHeader), m);
  }
  if (s->mode == kArmInThread) {
    CthAwaken(CthCreate((CthVoidFn)armAction, NULL, 0));
    return;
  }
  if (s->mode == kArmInCcd) {
    CcdCallOnCondition(CcdPROCESSOR_BEGIN_IDLE, armAction, NULL);
    return;
  }
  armAction(NULL);
}

void redResultHandler(void *vmsg) {
  PeState *s = CpvAccess(st);
  RedMsg *m = (RedMsg *)vmsg;
  if (m->mixed || m->count != CmiNumPes())
    fail(s, "reduction mixed passes or lost a contribution", m->pass,
         m->count);
  s->redDone++;
  CmiFree(m);
  // retry the postponed rescale point on every PE, from a separate handler
  CmiMessageHeader *r = (CmiMessageHeader *)CmiAlloc(sizeof(CmiMessageHeader));
  CmiSetHandler(r, retryH);
  CmiSyncBroadcastAllAndFree(sizeof(CmiMessageHeader), r);
}

void retryHandler(void *vmsg) {
  CmiFree(vmsg);
  if (!CmiRescalePending()) return; // one process: it was not postponed
  rescalePoint(CpvAccess(st));
}

void maybeDone(PeState *s) {
  if (s->doneSent || s->received != s->expected) return;
  s->doneSent = true;
  sendNote(kDone, s);
}

// PE 0: when every PE has seen all its hops and the rescales are done, ask
// every PE for its final numbers.
void maybeCollect(PeState *s) {
  if (CmiMyPe() != 0 || s->collecting) return;
  if (s->doneCount < CmiNumPes() || CmiRescalePass() < s->rescales) return;
  if (s->mode == kReduce && s->redDone < s->rescales) return;
  if (s->mode == kSeeds && s->seedsDone < s->expected) return;
  s->collecting = true;
  CmiMessageHeader *m = (CmiMessageHeader *)CmiAlloc(sizeof(CmiMessageHeader));
  CmiSetHandler(m, collectH);
  CmiSyncBroadcastAllAndFree(sizeof(CmiMessageHeader), m);
}

void seedInfo(void *, CldPackFn *pfn, int *len, int *queueing, int *priobits,
              unsigned int **prioptr) {
  static unsigned int prio = 0;
  *pfn = NULL;
  *len = (int)sizeof(SeedMsg);
  *queueing = CQS_QUEUEING_FIFO;
  *priobits = 0;
  *prioptr = &prio;
}

void createSeed(int tag) {
  SeedMsg *m = (SeedMsg *)CmiAlloc(sizeof(SeedMsg));
  CmiSetHandler(m, seedH);
  m->pass = CmiRescalePass();
  m->tag = tag;
  m->crossed = 0;
  CldEnqueue(CLD_ANYWHERE, m, seedInfoH);
}

void seedHandler(void *vmsg) {
  SeedMsg *m = (SeedMsg *)vmsg;
  m->crossed = m->pass < CmiRescalePass();
  CmiSetHandler(m, seedDoneH);
  CmiSyncSendAndFree(0, sizeof(SeedMsg), m);
}

void seedDoneHandler(void *vmsg) {
  PeState *s = CpvAccess(st);
  SeedMsg *m = (SeedMsg *)vmsg;
  if (s->seedRan[m->tag]) fail(s, "a seed ran twice", m->tag, m->pass);
  s->seedRan[m->tag] = 1;
  s->seedsDone++;
  s->seedsCrossed += m->crossed;
  CmiFree(m);
  maybeCollect(s);
}

void tokenHandler(void *vmsg) {
  PeState *s = CpvAccess(st);
  checkTime(s);
  TokenMsg *m = (TokenMsg *)vmsg;
  const int P = CmiNumPes();
  const int start = m->token % P;
  if ((start + m->hop) % P != CmiMyPe())
    fail(s, "token arrived at the wrong PE", m->token, m->hop);
  if (m->sentPass > CmiRescalePass())
    fail(s, "token from a later pass", m->sentPass, CmiRescalePass());
  if (m->sentPass < CmiRescalePass()) s->crossedTokens++;
  int &last = s->lastHop[m->token];
  const int first = (CmiMyPe() - start + P) % P;
  const int want = last < 0 ? first : last + P;
  if (m->hop != want) fail(s, "token hop out of order", m->token, m->hop);
  last = m->hop;
  s->received++;
  if (s->mode == kSeeds && CmiMyPe() == 0)
    createSeed(m->token * s->hops + m->hop);
  if (m->hop + 1 < s->hops) {
    m->hop++;
    m->sentPass = CmiRescalePass();
    CmiSyncSendAndFree((CmiMyPe() + 1) % P, sizeof(TokenMsg), m);
  } else {
    CmiFree(m);
  }
  maybeDone(s);
  maybeArm(s); // last: it may reach the rescale point
}

void finish(PeState *s) {
  const int P = CmiNumPes(), R = s->rescales;
  if (s->mode != kReduce && s->mode != kPointCheck) {
    for (int k = kLeft; k < kKinds; k++)
      if (s->sumRuns[k] != (long)P * R) {
        CmiPrintf("rescale_noop: %ld %s probes ran, expected %ld\n",
                  s->sumRuns[k], kKindName[k], (long)P * R);
        s->statErrors++;
      }
    if (P > 1 && s->sumAfterPoint[kLeft] + s->sumAfterPoint[kRight] < R) {
      CmiPrintf("rescale_noop: only %ld neighbour probes crossed a rescale "
                "point, expected at least %d\n",
                s->sumAfterPoint[kLeft] + s->sumAfterPoint[kRight], R);
      s->statErrors++;
    }
  }
  if (s->mode == kSeeds) {
    CmiPrintf("rescale_noop: %ld seeds ran, %ld crossed a rescale point\n",
              s->seedsDone, s->seedsCrossed);
    if (s->seedsDone != s->expected || s->seedsCrossed == 0) s->statErrors++;
  }
  if (s->statErrors != 0)
    CmiAbort("rescale_noop: FAIL, %d errors\n", s->statErrors);
  CmiPrintf("rescale_noop: PASS (%d processes, %d tokens x %d hops, %d "
            "rescales%s, longest arm-to-resume %.3f ms)\n",
            P, s->tokens, s->hops, R,
            s->mode == kReduce       ? ", each postponed by a reduction first"
            : s->mode == kPointCheck ? ", each postponed twice by the check"
                                     : "",
            s->statPointMs);
  CmiExit(0);
}

void checkStats(PeState *s, NoteMsg *m) {
  const int R = s->rescales;
  int bad = m->errors;
  if (m->received != m->expected) {
    CmiPrintf("rescale_noop: PE %d saw %ld of its %ld hops\n", m->pe,
              m->received, m->expected);
    bad++;
  }
  if (m->pass != R) {
    CmiPrintf("rescale_noop: PE %d is on pass %d, not %d\n", m->pe, m->pass, R);
    bad++;
  }
  if (s->mode == kReduce || s->mode == kPointCheck) {
    const int want = s->mode == kPointCheck ? 2 * R : CmiNumPes() > 1 ? R : 0;
    if (m->postponed != want) {
      CmiPrintf("rescale_noop: PE %d had %d postponed rescale points, "
                "expected %d\n",
                m->pe, m->postponed, want);
      bad++;
    }
  } else {
    if (m->postponed != 0) {
      CmiPrintf("rescale_noop: PE %d had %d postponed rescale points\n",
                m->pe, m->postponed);
      bad++;
    }
    for (int k = kSelf; k < kLocalKinds; k++)
      if (m->runs[k] != R || m->afterPoint[k] != R) {
        CmiPrintf("rescale_noop: PE %d: %s probes ran %ld times, %ld after "
                  "the rescale point; expected %d and %d\n",
                  m->pe, kKindName[k], m->runs[k], m->afterPoint[k], R, R);
        bad++;
      }
    if (m->timerRuns != R) {
      CmiPrintf("rescale_noop: PE %d: the rescale-point timer fired %d times, "
                "not %d\n",
                m->pe, m->timerRuns, R);
      bad++;
    }
  }
  for (int k = 0; k < kKinds; k++) {
    s->sumRuns[k] += m->runs[k];
    s->sumAfterPoint[k] += m->afterPoint[k];
  }
  if (m->pointMs > s->statPointMs) s->statPointMs = m->pointMs;
  CmiPrintf("rescale_noop: PE %d: %ld tokens crossed a rescale point\n",
            m->pe, m->crossedTokens);
  s->statErrors += bad;
}

void noteHandler(void *vmsg) {
  PeState *s = CpvAccess(st);
  NoteMsg *m = (NoteMsg *)vmsg;
  switch (m->kind) {
  case kReady:
    if (m->pass > kMaxRescales) fail(s, "ready for too late a pass", m->pass, 0);
    else s->ready[m->pass]++;
    CmiFree(m);
    maybeArm(s); // last: it may reach the rescale point
    return;
  case kDone:
    s->doneCount++;
    maybeCollect(s);
    break;
  case kStats:
    checkStats(s, m);
    if (++s->stats == CmiNumPes()) finish(s);
    break;
  }
  CmiFree(m);
}

// Sends this PE's final numbers once the timer of the last rescale point has
// fired and every local probe has run, or 10 s after the last arm.
void sendStats(void *, double) {
  PeState *s = CpvAccess(st);
  bool waiting = s->timerRuns < CmiRescalePass();
  for (int k = kSelf; k < kLocalKinds; k++)
    if (s->runs[k] < CmiRescalePass()) waiting = true;
  if (s->mode == kKeep && s->repointRuns < CmiRescalePass()) waiting = true;
  if (s->mode != kReduce && s->mode != kPointCheck && waiting &&
      CmiWallTimer() - s->armTime < 10.0) {
    CcdCallFnAfter(sendStats, NULL, 5.0);
    return;
  }
  if (s->mode == kKeep && s->repointRuns != CmiRescalePass())
    fail(s, "-keep: repoint messages run / passes", s->repointRuns,
         CmiRescalePass());
  sendNote(kStats, s);
}

void collectHandler(void *vmsg) {
  CmiFree(vmsg);
  sendStats(NULL, 0);
}

// -keep: CmiRescaleStartupHandlerCount() on the first pass before and after
// the topology calls, and at the end of the registrations
int g_keepBefore, g_keepAfter, g_keepAll;

void startFn(int argc, char **argv) {
  const int pass = CmiRescalePass();
  // The arguments are the first pass's on every pass.
  // -keep: the first pass registers one handler before the topology calls
  const bool keep = CmiGetArgFlag(argv, "-keep");
  const bool kept = keep && pass > 0;
  int keepCount[3] = {0, 0, 0}; // the survivor pass's counts
  if (keep && pass == 0) {
    g_keptH = CmiRegisterHandler(keptHandler);
    g_keepBefore = CmiRescaleStartupHandlerCount();
  } else if (kept) {
    CmiRescaleKeepHandlers(g_keepBefore);
    keepCount[0] = CmiRescaleStartupHandlerCount();
  }
  CmiInitCPUAffinity(argv);
  CmiInitCPUTopology(argv);
  if (keep && pass == 0) g_keepAfter = CmiRescaleStartupHandlerCount();
  if (kept) keepCount[1] = CmiRescaleStartupHandlerCount();

  Mode mode = keep ? kKeep : kPlain;
  if (CmiGetArgFlag(argv, "-reduce")) mode = kReduce;
  if (CmiGetArgFlag(argv, "-pointcheck")) mode = kPointCheck;
  if (CmiGetArgFlag(argv, "-wrongreg")) mode = kWrongReg;
  if (CmiGetArgFlag(argv, "-skipreg")) mode = kSkipReg;
  if (CmiGetArgFlag(argv, "-exitwhilepending")) mode = kExitWhilePending;
  if (CmiGetArgFlag(argv, "-armInThread")) mode = kArmInThread;
  if (CmiGetArgFlag(argv, "-armInCcd")) mode = kArmInCcd;
  if (CmiGetArgFlag(argv, "-pointInStart")) mode = kPointInStart;
  if (CmiGetArgFlag(argv, "-latereg")) mode = kLateReg;
  if (CmiGetArgFlag(argv, "-exitrace")) mode = kExitRace;
  if (CmiGetArgFlag(argv, "-seeds")) mode = kSeeds;
  argc = CmiGetArgc(argv);

  const char *refusal = CmiRescaleRefusal();
  if (pass == 0 && CmiMyPe() == 0)
    CmiPrintf("rescale_noop: CmiRescaleRefusal(): %s\n",
              refusal != NULL ? refusal : "NULL");

  int h[kHandlers];
  if (kept) {
    CmiRescaleKeepHandlers(-1);
    keepCount[2] = CmiRescaleStartupHandlerCount();
    // the kept slot must run the resume hook's repoint
    KeptMsg *m = (KeptMsg *)CmiAlloc(sizeof(KeptMsg));
    CmiSetHandler(m, g_keptH);
    m->pass = pass;
    CmiSyncSendAndFree(CmiMyPe(), sizeof(KeptMsg), m);
    const int first[kHandlers] = {tokenH, armH,       noteH,  collectH,
                                  probeH, redResultH, retryH, stopH};
    for (int i = 0; i < kHandlers; i++) h[i] = first[i];
  } else {
    // -wrongreg: the survivor pass registers another function first
    h[0] = tokenH = CmiRegisterHandler(
        pass > 0 && mode == kWrongReg ? stopHandler : tokenHandler);
    h[1] = armH = CmiRegisterHandler(armHandler);
    h[2] = noteH = CmiRegisterHandler(noteHandler);
    h[3] = collectH = CmiRegisterHandler(collectHandler);
    h[4] = probeH = CmiRegisterHandler(probeHandler);
    h[5] = redResultH = CmiRegisterHandler(redResultHandler);
    h[6] = retryH = CmiRegisterHandler(retryHandler);
    // -skipreg: the survivor pass leaves out its last registration
    if (pass == 0 || mode != kSkipReg)
      h[7] = stopH = CmiRegisterHandler(stopHandler);
    else
      h[7] = stopH;
  }
  if (mode == kSeeds) {
    seedH = CmiRegisterHandler(seedHandler);
    seedDoneH = CmiRegisterHandler(seedDoneHandler);
    seedInfoH = CldRegisterInfoFn(seedInfo);
  }
  if (keep && pass == 0) g_keepAll = CmiRescaleStartupHandlerCount();
  // -latereg, -keep: one more registration than on the first pass
  const int extraH = pass > 0 && (mode == kLateReg || mode == kKeep)
                         ? CmiRegisterHandler(extraHandler)
                         : -1;
  // -keep: nothing of the first pass's start function remains after the new
  // registration, so keeping all that remain, or 0, keeps nothing
  if (kept) {
    CmiRescaleKeepHandlers(-1);
    CmiRescaleKeepHandlers(0);
  }

  if (mode == kPointCheck) {
    static const int kinds[] = {CMI_RESCALE_POINT_OPEN, CMI_RESCALE_POINT_PAIR};
    static const char *const names[] = {"test-open", "test-pair"};
    CmiRescaleSetPointCheck(2, kinds, names, pointCheck);
  }

  CpvInitialize(PeState *, st);
  PeState *s;
  const int P = CmiNumPes();
  if (pass == 0) {
    if (CpvAccess(st) != NULL) CmiAbort("rescale_noop: Cpv not fresh\n");
    s = CpvAccess(st) = new PeState();
    s->mode = mode;
    s->tokens = argc > 1 ? atoi(argv[1]) : 16;
    s->hops = argc > 2 ? atoi(argv[2]) : 2000;
    s->rescales = argc > 3 ? atoi(argv[3]) : 2;
    if (s->rescales > kMaxRescales) s->rescales = kMaxRescales;
    if (mode == kExitRace && P < 2)
      CmiAbort("rescale_noop: -exitrace needs at least 2 processes\n");
    s->lastHop.assign(s->tokens, -1);
    if (mode == kSeeds) s->seedRan.assign((size_t)s->tokens * s->hops, 0);
    for (int t = 0; t < s->tokens; t++) {
      const int r = (CmiMyPe() - t % P + P) % P;
      if (r < s->hops) s->expected += (s->hops - 1 - r) / P + 1;
    }
    s->initTime = CmiInitTime();
    s->numPes = P;
    s->physNodes = CmiNumPhysicalNodes();
    s->physRank = CmiPhysicalRank(CmiMyPe());
    for (int pe = 0; pe < P; pe++) s->physNodeOf.push_back(CmiPhysicalNodeID(pe));
    for (int i = 0; i < kHandlers; i++) s->handlers[i] = h[i];
    s->lastTime = CmiWallTimer();
    if (CmiMyPe() == 0)
      CmiPrintf("rescale_noop: %d processes, %d tokens x %d hops, %d "
                "rescales\n",
                P, s->tokens, s->hops, s->rescales);
  } else {
    s = CpvAccess(st);
    if (s == NULL)
      CmiAbort("rescale_noop: survivor pass %d lost the per-PE state\n", pass);
    checkTime(s);
    const double pointMs = (CmiWallTimer() - s->armTime) * 1e3;
    if (pointMs > s->maxPointMs) s->maxPointMs = pointMs;
    if (CmiInitTime() != s->initTime) fail(s, "CmiInitTime changed", pass, 0);
    if (P != s->numPes) fail(s, "the number of PEs changed", P, s->numPes);
    for (int i = 0; i < kHandlers; i++)
      if (h[i] != s->handlers[i])
        fail(s, "handler index moved", h[i], s->handlers[i]);
    if (mode == kLateReg && extraH <= s->lateH)
      fail(s, "the extra handler was not appended after the late one",
           extraH, s->lateH);
    if (mode == kKeep) {
      const int want[3] = {g_keepBefore, g_keepAfter, g_keepAll};
      for (int i = 0; i < 3; i++)
        if (keepCount[i] != want[i])
          fail(s, "-keep: start-function handler count", keepCount[i],
               want[i]);
      if (extraH <= s->handlers[kHandlers - 1])
        fail(s, "-keep: the new handler was not appended", extraH,
             s->handlers[kHandlers - 1]);
      if (CmiRescaleStartupHandlerCount() != g_keepAll + 1)
        fail(s, "-keep: count after the new handler",
             CmiRescaleStartupHandlerCount(), g_keepAll + 1);
    }
    if (refusal != NULL) fail(s, "CmiRescaleRefusal() is not NULL", pass, 0);
    if (g_hookCalls != pass || g_hookPass != pass)
      fail(s, "resume hook calls / pass", g_hookCalls, g_hookPass);
    if (CmiNumPhysicalNodes() != s->physNodes)
      fail(s, "CmiNumPhysicalNodes changed", CmiNumPhysicalNodes(),
           s->physNodes);
    if (CmiPhysicalRank(CmiMyPe()) != s->physRank)
      fail(s, "CmiPhysicalRank changed", CmiPhysicalRank(CmiMyPe()),
           s->physRank);
    for (int pe = 0; pe < P; pe++)
      if (CmiPhysicalNodeID(pe) != s->physNodeOf[pe])
        fail(s, "CmiPhysicalNodeID changed", pe, CmiPhysicalNodeID(pe));
    if (CmiMyPe() == 0)
      CmiPrintf("rescale_noop: pass %d, PE 0 resumed %.3f ms after its arm\n",
                pass, pointMs);
  }

  if (pass == 0) {
    for (int t = CmiMyPe(); t < s->tokens; t += P) {
      TokenMsg *m = (TokenMsg *)CmiAlloc(sizeof(TokenMsg));
      CmiSetHandler(m, tokenH);
      m->sentPass = 0;
      m->token = t;
      m->hop = 0;
      CmiSyncSendAndFree(CmiMyPe(), sizeof(TokenMsg), m);
    }
  }
  if (mode == kPointInStart && pass == 0) {
    // the arm message, and so the rescale point, runs here, inside the start
    // function
    ArmMsg *m = (ArmMsg *)CmiAlloc(sizeof(ArmMsg));
    CmiSetHandler(m, armH);
    m->pass = pass;
    CmiSyncSendAndFree(CmiMyPe(), sizeof(ArmMsg), m);
    const double t0 = CmiWallTimer();
    while (CmiWallTimer() - t0 < 10.0) CsdSchedulePoll();
    CmiAbort("rescale_noop: -pointInStart: the rescale point did not abort "
             "within 10 s\n");
  }
  maybeDone(s);
  sendNote(kReady, s);
  // the last rescale may come after every hop is done
  maybeCollect(s);
}

// Runs after the node teardown, so it prints with printf.
void exitHook(int exitcode) {
  printf("rescale_noop: exit hook, status %d, pass %d\n", exitcode,
         CmiRescalePass());
  fflush(stdout);
}

} // namespace

int main(int argc, char **argv) {
  setvbuf(stdout, NULL, _IOLBF, 0);
  CmiSetExitHook(exitHook);
  CmiSetRescaleResumeHook(resumeHook);
  bool plainInit = false;
  for (int i = 1; i < argc; i++)
    if (strcmp(argv[i], "-plainInit") == 0) {
      plainInit = true;
      for (int j = i; j < argc; j++) argv[j] = argv[j + 1];
      argc--;
      break;
    }
  if (plainInit)
    ConverseInit(argc, argv, startFn, 0, 0);
  else
    ConverseInitRescalable(argc, argv, startFn);
  return 0;
}
