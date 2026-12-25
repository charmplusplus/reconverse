// Rescales that remove processes, one PE per process.
//
//   reconverse_rescale_shrink <step> [<step> ...] +pe <processes>
//
// Each step is a comma-separated list of the PEs that leave, in the numbering
// of that moment. In each pass every PE sends every PE, itself included, one
// message of each size (small, eager, rendezvous), and contributes to a
// reduction; PE 0 also broadcasts. A message carries its sender's launch rank
// and the pass, and the receiver checks both against the membership it
// computes itself. When PE 0 has every PE's report it starts the next step.
//
// A process that leaves returns from ConverseInitRescalable; main then prints
// "left after rescale K". PE 0 prints "rescale_shrink: PASS".
#include "converse.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <vector>

namespace {
const int kSizes[] = {64, 4000, 300000};
const int kNsizes = 3;

struct Msg {
  CmiMessageHeader header;
  int pass, senderLaunch, senderPe, sizeIdx;
};
struct Red {
  CmiMessageHeader header;
  int pass, count;
};

std::vector<std::vector<int>> g_steps; // PEs that leave, per step
std::vector<int> g_launchOf;           // current PE -> launch PE
int g_launchPe = -1;
int g_got = 0, g_bcast = 0, g_reported = 0;
int dataH, bcastH, reportH, redH, armH;

void die(const char *what, int a, int b) {
  CmiAbort("rescale_shrink: PE %d pass %d: %s (%d, %d)\n", CmiMyPe(),
           CmiRescalePass(), what, a, b);
}

// The membership after a step: numbers below the new count stay, and the
// others that stay fill the holes in order.
std::vector<int> survivorsOf(int n, const std::vector<int> &leave) {
  std::vector<char> keep(n, 1);
  for (int p : leave) keep[p] = 0;
  const int m = n - (int)leave.size();
  std::vector<int> r(m), high;
  for (int p = m; p < n; p++)
    if (keep[p]) high.push_back(p);
  size_t next = 0;
  for (int i = 0; i < m; i++) r[i] = keep[i] ? i : high[next++];
  return r;
}

void sendEmpty(int pe, int h) {
  void *m = CmiAlloc(sizeof(CmiMessageHeader));
  CmiSetHandler(m, h);
  CmiSyncSendAndFree(pe, sizeof(CmiMessageHeader), m);
}

void check() {
  if (g_got == CmiNumPes() * kNsizes && g_bcast == 1) sendEmpty(0, reportH);
}

void dataHandler(void *v) {
  Msg *m = (Msg *)v;
  if (m->pass != CmiRescalePass()) die("message of another pass", m->pass, 0);
  if (m->senderPe < 0 || m->senderPe >= CmiNumPes())
    die("sender out of range", m->senderPe, CmiNumPes());
  if (g_launchOf[m->senderPe] != m->senderLaunch)
    die("message from the wrong process", m->senderLaunch, m->senderPe);
  const char *p = (const char *)v;
  for (int i = sizeof(Msg); i < kSizes[m->sizeIdx]; i++)
    if (p[i] != (char)(m->senderLaunch + m->pass)) die("payload", i, p[i]);
  CmiFree(v);
  g_got++;
  check();
}

void bcastHandler(void *v) {
  Msg *m = (Msg *)v;
  if (m->pass != CmiRescalePass()) die("broadcast of another pass", m->pass, 0);
  CmiFree(v);
  if (++g_bcast > 1) die("broadcast arrived twice", g_bcast, 0);
  check();
}

void *merge(int *, void *local, void **remote, int n) {
  for (int i = 0; i < n; i++) ((Red *)local)->count += ((Red *)remote[i])->count;
  return local;
}

// PE 0: one report from each PE, and one more for the reduction
void report() {
  if (++g_reported < CmiNumPes() + 1) return;
  if (CmiRescalePass() == (int)g_steps.size()) {
    CmiPrintf("rescale_shrink: PASS, %d of the first PEs remain\n",
              CmiNumPes());
    CmiExit(0);
    return;
  }
  for (int pe = CmiNumPes() - 1; pe >= 0; pe--) sendEmpty(pe, armH);
}
void reportHandler(void *v) {
  CmiFree(v);
  report();
}
void redHandler(void *v) {
  Red *r = (Red *)v;
  if (r->pass != CmiRescalePass() || r->count != CmiNumPes())
    die("reduction", r->pass, r->count);
  CmiFree(v);
  report();
}

void armHandler(void *v) {
  CmiFree(v);
  const std::vector<int> &leave = g_steps[CmiRescalePass()];
  std::vector<char> avail(CmiNumPes(), 1);
  for (int p : leave) avail[p] = 0;
  const char *why = CmiRescaleMembershipRefusal();
  if (why != nullptr) {
    if (CmiMyPe() == 0) CmiPrintf("rescale_shrink: refused: %s\n", why);
    if (CmiMyPe() == 0) CmiExit(0);
    return;
  }
  CmiRescaleRequest(avail.data(), CmiNumPes(),
                    CmiNumPes() - (int)leave.size());
  CmiSetRescalePending(1);
  ConverseCleanup();
  // every queue is empty here, so nothing may postpone this point
  die("the rescale point was postponed", 0, 0);
}

void start(int, char **) {
  dataH = CmiRegisterHandler(dataHandler);
  bcastH = CmiRegisterHandler(bcastHandler);
  reportH = CmiRegisterHandler(reportHandler);
  redH = CmiRegisterHandler(redHandler);
  armH = CmiRegisterHandler(armHandler);
  const int pass = CmiRescalePass();
  if (pass == 0) {
    g_launchPe = CmiMyPe();
    for (int i = 0; i < CmiNumPes(); i++) g_launchOf.push_back(i);
  } else {
    const int oldN = (int)g_launchOf.size();
    std::vector<int> keep = survivorsOf(oldN, g_steps[pass - 1]);
    std::vector<int> now;
    for (int p : keep) now.push_back(g_launchOf[p]);
    if (!CmiRescaleMembershipChanged()) die("no membership change", 0, 0);
    for (int i = 0; i < (int)keep.size(); i++)
      if (CmiRescaleNewNode(keep[i]) != i)
        die("CmiRescaleNewNode", keep[i], CmiRescaleNewNode(keep[i]));
    for (int p : g_steps[pass - 1])
      if (CmiRescaleNewNode(p) != -1) die("CmiRescaleNewNode of a leaver", p, 0);
    g_launchOf = now;
  }
  if ((int)g_launchOf.size() != CmiNumPes() ||
      CmiNumNodes() != CmiNumPes() || CmiMyNode() != CmiMyPe())
    die("PE count", (int)g_launchOf.size(), CmiNumPes());
  if (g_launchOf[CmiMyPe()] != g_launchPe) die("my PE", g_launchPe, 0);
  g_got = g_bcast = g_reported = 0;

  for (int pe = 0; pe < CmiNumPes(); pe++)
    for (int k = 0; k < kNsizes; k++) {
      Msg *m = (Msg *)CmiAlloc(kSizes[k]);
      memset((char *)m + sizeof(CmiMessageHeader), g_launchPe + pass,
             kSizes[k] - sizeof(CmiMessageHeader));
      CmiSetHandler(m, dataH);
      m->pass = pass;
      m->senderLaunch = g_launchPe;
      m->senderPe = CmiMyPe();
      m->sizeIdx = k;
      CmiSyncSendAndFree(pe, kSizes[k], m);
    }
  if (CmiMyPe() == 0) {
    Msg *m = (Msg *)CmiAlloc(sizeof(Msg));
    CmiSetHandler(m, bcastH);
    m->pass = pass;
    CmiSyncBroadcastAllAndFree(sizeof(Msg), m);
  }
  Red *r = (Red *)CmiAlloc(sizeof(Red));
  CmiSetHandler(r, redH);
  r->pass = pass;
  r->count = 1;
  CmiReduce(r, sizeof(Red), merge);
}
} // namespace

int main(int argc, char **argv) {
  for (int i = 1; i < argc && argv[i][0] != '+'; i++) {
    std::vector<int> leave;
    for (char *t = strtok(argv[i], ","); t != nullptr; t = strtok(nullptr, ","))
      leave.push_back(atoi(t));
    g_steps.push_back(leave);
  }
  ConverseInitRescalable(argc, argv, (CmiStartFn)start);
  printf("rescale_shrink: launch PE %d left after rescale %d\n", g_launchPe,
         CmiRescalePass());
  return 0;
}
