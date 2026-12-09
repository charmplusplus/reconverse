// No-op rescale in the middle of a counted ring (shrink/expand step R2a).
//
//   reconverse_rescale_noop [tokens [hops [rescales]]] +pe <processes>
//
// One PE per process. `tokens` tokens circulate, token t starting on PE
// t % P and making `hops` hops to the next PE each time. While they are in
// flight PE 0 starts `rescales` no-op rescales, one after the other: it
// broadcasts an arm message, and every PE's arm handler requests the no-op
// rescale and calls ConverseCleanup, which leaves the scheduler, waits until
// no message is in flight between processes, and lands in
// ConverseInitRescalable, which runs ConverseInit and this start function
// again. Tokens queued at the cut stay queued and are delivered afterwards;
// with +rescale_test_pump every process instead runs its queued messages at
// the cut, and the handlers keep what they get there until the job resumes,
// as Charm++'s buffering handler does.
//
// Checks, on every PE: each token arrives at each of its hops exactly once and
// in order (so nothing is lost or duplicated across the cut); every hop this
// PE should see arrives; CmiWallTimer never goes backwards (in particular not
// across the cut) and CmiInitTime does not change; the PE number and process
// count stay; the handler indices on a survivor pass equal the first pass's;
// a per-PE variable initialized on the first pass keeps its value; and every
// PE comes through all the rescales. PE 0 prints "rescale_noop: PASS".

#include "converse.h"

#include <stdio.h>
#include <stdlib.h>
#include <vector>

namespace {

struct TokenMsg {
  CmiMessageHeader header;
  int token;
  int hop;
};

struct ArmMsg {
  CmiMessageHeader header;
  int pass; // the pass the rescale ends; the survivor pass is pass + 1
};

struct NoteMsg {
  CmiMessageHeader header;
  int kind; // kReady, kDone or kStats
  int pe;
  int pass;
  long received;
  long expected;
  int errors;
  double cutMs; // stats: the longest time from an arm to the resume
};

enum { kReady, kDone, kStats };
enum { kMaxRescales = 16 };

// Per-PE state. A Cpv, so that the survivor pass's CpvInitialize must keep
// the cell the first pass filled in.
struct PeState {
  int tokens = 0, hops = 0, rescales = 0;
  std::vector<int> lastHop; // per token, -1 before its first hop here
  long received = 0, expected = 0;
  int errors = 0;
  double lastTime = 0;   // the latest CmiWallTimer reading
  double initTime = 0;   // CmiInitTime on the first pass
  double armTime = 0;    // CmiWallTimer in the last arm handler
  double maxCutMs = 0;   // longest arm-to-resume time
  int handlers[5] = {0}; // first-pass indices
  std::vector<void *> held; // messages run at the cut, delivered after it
  int pe0Numpes = 0;
  bool doneSent = false;
  // PE 0 only
  int lastArmed = 0;     // rescales armed so far
  int ready[kMaxRescales + 1] = {0};
  int doneCount = 0;
  bool collecting = false;
  int stats = 0;
  int statErrors = 0;
  double statCutMs = 0;
};
CpvDeclare(PeState *, st);

int tokenH, armH, noteH, collectH, notePeH;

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

// At the cut (a process running its queued messages there), keep the message
// for after it, as Charm++'s _bufferHandler does.
bool holdAtCut(void *msg) {
  if (!CmiRescalePending()) return false;
  CpvAccess(st)->held.push_back(msg);
  return true;
}

void sendNote(int kind, PeState *s) {
  NoteMsg *m = (NoteMsg *)CmiAlloc(sizeof(NoteMsg));
  CmiSetHandler(m, noteH);
  m->kind = kind;
  m->pe = CmiMyPe();
  m->pass = CmiRescalePass();
  m->received = s->received;
  m->expected = s->expected;
  m->errors = s->errors;
  m->cutMs = s->maxCutMs;
  CmiSyncSendAndFree(0, sizeof(NoteMsg), m);
}

// PE 0: start rescale k (k = 0, 1, ...) once every PE is through pass k's
// start function and PE 0 has seen its share of the traffic. Never while a
// PE is still in its start function: the topology gather there is a
// Converse collective, and the cut must not cut through one.
void maybeArm(PeState *s) {
  const int pass = CmiRescalePass();
  if (CmiMyPe() != 0 || s->lastArmed >= s->rescales || s->lastArmed != pass)
    return;
  if (s->ready[pass] < CmiNumPes()) return;
  const long threshold = s->expected * (pass + 1) / (s->rescales + 2);
  if (s->received < threshold) return;
  s->lastArmed = pass + 1;
  ArmMsg *m = (ArmMsg *)CmiAlloc(sizeof(ArmMsg));
  CmiSetHandler(m, armH);
  m->pass = pass;
  CmiSyncBroadcastAllAndFree(sizeof(ArmMsg), m);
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
  s->collecting = true;
  CmiMessageHeader *m = (CmiMessageHeader *)CmiAlloc(sizeof(CmiMessageHeader));
  CmiSetHandler(m, collectH);
  CmiSyncBroadcastAllAndFree(sizeof(CmiMessageHeader), m);
}

void tokenHandler(void *vmsg) {
  if (holdAtCut(vmsg)) return;
  PeState *s = CpvAccess(st);
  checkTime(s);
  TokenMsg *m = (TokenMsg *)vmsg;
  const int P = CmiNumPes();
  const int start = m->token % P;
  if ((start + m->hop) % P != CmiMyPe())
    fail(s, "token arrived at the wrong PE", m->token, m->hop);
  int &last = s->lastHop[m->token];
  const int first = (CmiMyPe() - start + P) % P;
  const int want = last < 0 ? first : last + P;
  if (m->hop != want) fail(s, "token hop out of order", m->token, m->hop);
  last = m->hop;
  s->received++;
  if (m->hop + 1 < s->hops) {
    m->hop++;
    CmiSyncSendAndFree((CmiMyPe() + 1) % P, sizeof(TokenMsg), m);
  } else {
    CmiFree(m);
  }
  maybeArm(s);
  maybeDone(s);
}

void armHandler(void *vmsg) {
  PeState *s = CpvAccess(st);
  checkTime(s);
  ArmMsg *m = (ArmMsg *)vmsg;
  if (m->pass != CmiRescalePass())
    fail(s, "arm message for another pass", m->pass, CmiRescalePass());
  CmiFree(m);
  s->armTime = CmiWallTimer();
  CmiRescaleRequest(NULL, CmiNumNodes(), CmiNumNodes());
  CmiSetRescalePending(1);
  ConverseCleanup();
  fail(s, "ConverseCleanup returned", 0, 0);
}

void noteHandler(void *vmsg) {
  if (holdAtCut(vmsg)) return;
  PeState *s = CpvAccess(st);
  NoteMsg *m = (NoteMsg *)vmsg;
  switch (m->kind) {
  case kReady:
    if (m->pass > kMaxRescales) fail(s, "ready for too late a pass", m->pass, 0);
    else s->ready[m->pass]++;
    maybeArm(s);
    break;
  case kDone:
    s->doneCount++;
    maybeCollect(s);
    break;
  case kStats:
    s->stats++;
    s->statErrors += m->errors;
    if (m->received != m->expected) {
      CmiPrintf("rescale_noop: PE %d saw %ld of its %ld hops\n", m->pe,
                m->received, m->expected);
      s->statErrors++;
    }
    if (m->pass != s->rescales) {
      CmiPrintf("rescale_noop: PE %d is on pass %d, not %d\n", m->pe, m->pass,
                s->rescales);
      s->statErrors++;
    }
    if (m->cutMs > s->statCutMs) s->statCutMs = m->cutMs;
    if (s->stats == CmiNumPes()) {
      if (s->statErrors != 0)
        CmiAbort("rescale_noop: FAIL, %d errors\n", s->statErrors);
      CmiPrintf("rescale_noop: PASS (%d processes, %d tokens x %d hops, %d "
                "rescales, longest arm-to-resume %.3f ms)\n",
                CmiNumPes(), s->tokens, s->hops, s->rescales, s->statCutMs);
      CmiExit(0);
    }
    break;
  }
  CmiFree(m);
}

void collectHandler(void *vmsg) {
  if (holdAtCut(vmsg)) return;
  CmiFree(vmsg);
  sendNote(kStats, CpvAccess(st));
}

void startFn(int argc, char **argv) {
  const int pass = CmiRescalePass();
  // The arguments are the first pass's on every pass.
  CmiInitCPUAffinity(argv);
  CmiInitCPUTopology(argv);

  int h[5];
  h[0] = tokenH = CmiRegisterHandler(tokenHandler);
  h[1] = armH = CmiRegisterHandler(armHandler);
  h[2] = noteH = CmiRegisterHandler(noteHandler);
  h[3] = collectH = CmiRegisterHandler(collectHandler);
  h[4] = notePeH = CmiRegisterHandler(noteHandler); // twice: replay keeps both

  CpvInitialize(PeState *, st);
  PeState *s;
  if (pass == 0) {
    if (CpvAccess(st) != NULL) CmiAbort("rescale_noop: Cpv not fresh\n");
    s = CpvAccess(st) = new PeState();
    s->tokens = argc > 1 ? atoi(argv[1]) : 16;
    s->hops = argc > 2 ? atoi(argv[2]) : 2000;
    s->rescales = argc > 3 ? atoi(argv[3]) : 2;
    if (s->rescales > kMaxRescales) s->rescales = kMaxRescales;
    s->lastHop.assign(s->tokens, -1);
    const int P = CmiNumPes();
    for (int t = 0; t < s->tokens; t++) {
      const int r = (CmiMyPe() - t % P + P) % P;
      if (r < s->hops) s->expected += (s->hops - 1 - r) / P + 1;
    }
    s->initTime = CmiInitTime();
    s->pe0Numpes = CmiNumPes();
    for (int i = 0; i < 5; i++) s->handlers[i] = h[i];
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
    const double cutMs = (CmiWallTimer() - s->armTime) * 1e3;
    if (cutMs > s->maxCutMs) s->maxCutMs = cutMs;
    if (CmiInitTime() != s->initTime)
      fail(s, "CmiInitTime changed", pass, 0);
    if (CmiNumPes() != s->pe0Numpes)
      fail(s, "the number of PEs changed", CmiNumPes(), s->pe0Numpes);
    for (int i = 0; i < 5; i++)
      if (h[i] != s->handlers[i])
        fail(s, "handler index moved", h[i], s->handlers[i]);
    if (CmiMyPe() == 0)
      CmiPrintf("rescale_noop: pass %d, PE 0 resumed %.3f ms after its arm "
                "message; %zu messages held at the cut\n",
                pass, cutMs, s->held.size());
  }

  // Messages run at the cut, delivered now in the order they came.
  std::vector<void *> held;
  held.swap(s->held);
  for (void *m : held)
    CmiSyncSendAndFree(CmiMyPe(), ((CmiMessageHeader *)m)->messageSize, m);

  if (pass == 0) {
    const int P = CmiNumPes();
    for (int t = CmiMyPe(); t < s->tokens; t += P) {
      TokenMsg *m = (TokenMsg *)CmiAlloc(sizeof(TokenMsg));
      CmiSetHandler(m, tokenH);
      m->token = t;
      m->hop = 0;
      CmiSyncSendAndFree(CmiMyPe(), sizeof(TokenMsg), m);
    }
  }
  sendNote(kReady, s);
  // the last rescale may come after every hop is done
  maybeCollect(s);
}

} // namespace

int main(int argc, char **argv) {
  // line-buffered, so that a hang or an abort keeps what was printed
  setvbuf(stdout, NULL, _IOLBF, 0);
  ConverseInitRescalable(argc, argv, startFn, 0, 0);
  return 0;
}
