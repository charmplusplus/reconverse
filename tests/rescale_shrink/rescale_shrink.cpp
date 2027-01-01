// Rescales that remove and add processes, one PE per process.
//
//   reconverse_rescale_shrink <step> [<step> ...] +pe <processes>
//
// Each step is a comma-separated list of the PEs that leave, in the numbering
// of that moment, and may end in +<n>: n processes join ("+2", "1,3+1"). The
// test's launcher (expand.sh) starts those with the same steps and
// +newcomer. In each pass every PE sends every PE, itself included, one
// message of each size (small, eager, rendezvous), and contributes to a
// reduction; PE 0 also broadcasts. A message carries its sender's launch rank
// and its receiver's, and the pass, and the receiver checks them against the
// membership it computes itself. In each pass every PE also checks that the
// topology says all are on one host. When PE 0 has every PE's report it starts the next step.
//
// -queued=<PE>: at the first step that PE has a message in its queue, so the
// rescale point is postponed; the message must run before the change.
// -queuedtask=<PE>: the same with a message in its task queue (CMK_TASKQUEUE).
// -queuedseed=<PE>: the same with a seed (CLD_ANYWHERE) in the balancer's queue.
// -seeds: in each pass PE 0 creates seeds twice, many and then few. Each must
// run once, and every PE, also one that joined, must run some of the few: PE 0
// must know that the many have run there.
// -waitonly: the first step waits for one process more than it takes in, which
// is refused when the job ends.
// -morehandlers: registers one handler more, so that the process cannot join.
// -otherbuild, -otherpackets, -otherprovider: another identity, another size of
// LCI's packets or another libfabric provider, with the same effect.
// -providerhint: names the tcp provider to LCI, which must not count as another.
// -waitexit=<pid>: PE 0 waits for the end of that process before the first step.
// -latehandler=handler|start|point: every PE registers a handler that a process
// that joins lacks: before the first request, in the start function of pass 1, or
// between a request that adds a process and the rescale point. The request, or
// the rescale point, aborts.
// -startrequest: the first pass's start function makes a request that adds a
// process; the first step replaces it.
// -joinhandler: a process that joins sends itself a message whose handler
// registers one, so that the process cannot join.
// -nowait: requests a step without waiting for the processes that it takes in.
// -askanyway: requests a removal although it is refused, which aborts.
// -die=abort:<rank>, -die=kill:<rank>: after the last step the process of that
// launch rank aborts, or is killed, and the PEs of all others never return to
// the scheduler. Every process of the job must end.
// -stopjoin=<pid>: PE 0 stops that process, which waits to join, before the first
// step takes it in; expand.sh kills it once the coordinator has admitted it.
// -waithandler: a process that joins registers a handler while it waits.
// -notopology: the start function does not call CmiInitCPUTopology itself.
// -checkoptions: every start function must get the argument -joboption, and not
// -ownoption (expand.sh gives them to the job and to those that join).
// -oncore: with +pemap 0-<n>, in each pass every PE must be bound to the CPU of
// its number (Linux; for steps that renumber no process).
// -distinct: in each pass every PE must be bound to one CPU, and no two to the
// same one (Linux).
//
// A process that leaves returns from ConverseInitRescalable; main then prints
// "left after rescale K". PE 0 prints "rescale_shrink: PASS".
#include "converse.h"
#include <ctype.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <algorithm>
#include <string>
#include <vector>

#ifndef RESCALE_SHRINK_VARIANT
#define RESCALE_SHRINK_VARIANT 1
#endif
// Gives the two programs built from this file different build ids.
extern const int rescaleShrinkVariant = RESCALE_SHRINK_VARIANT;

namespace {
const int kSizes[] = {64, 4000, 300000};
const int kNsizes = 3;

struct Msg {
  CmiMessageHeader header;
  int pass, senderLaunch, senderPe, destLaunch, sizeIdx;
};
struct Red {
  CmiMessageHeader header;
  int pass, count;
};

struct Step {
  std::vector<int> leave;
  int join;
};
std::vector<Step> g_steps;
int g_startPes = 0;                    // PEs at the start of the job
int g_killCoord = 0;                   // -killcoord=<pid of the coordinator>
int g_stopCoord = 0;                   // -stopcoord=<pid>: it answers no more
int g_killJoin = 0;                    // -killjoin=<pid of the one that waits>
std::vector<int> g_launchOf;           // current PE -> launch PE
int g_launchPe = -1;
int g_nextLaunch = 0;                  // the next process to join gets this
int g_got = 0, g_bcast = 0, g_reported = 0;
int g_queued = -1;                     // -queued=<PE>, -queuedtask=<PE>
bool g_queuedTask = false;             // -queuedtask
bool g_queuedSeed = false;             // -queuedseed
bool g_seeds = false;                  // -seeds
int g_wave = 0;                        // PE 0: 0 many, 1 few
std::vector<int> g_ranOn;              // PE 0: seeds of this wave per PE
bool g_waitOnly = false;               // -waitonly
bool g_noWait = false;                 // -nowait
std::string g_lateHandler;             // -latehandler=
bool g_startRequest = false;           // -startrequest
bool g_joinHandler = false;            // -joinhandler
bool g_waitHandler = false;            // -waithandler
bool g_checkOptions = false;           // -checkoptions
bool g_noTopology = false;             // -notopology
int g_stopJoin = 0;                    // -stopjoin=<pid of the one that waits>
bool g_moreHandlers = false;           // -morehandlers
bool g_otherBuild = false;             // -otherbuild
int g_waitExit = 0;                    // -waitexit=<pid>
bool g_askAnyway = false;              // -askanyway
int g_dies = -1;                       // -die=...:<rank>
bool g_dieKilled = false;              // -die=kill
bool g_onCore = false;                 // -oncore
bool g_distinct = false;               // -distinct
std::vector<int> g_cpus;               // PE 0: the CPU of each report
int dataH, bcastH, reportH, redH, armH, waitH, queuedH;
int seedH, seedDoneH, seedInfoH;

void die(const char *what, int a, int b) {
  CmiAbort("rescale_shrink: PE %d pass %d: %s (%d, %d)\n", CmiMyPe(),
           CmiRescalePass(), what, a, b);
}

// The membership after a step: those that stay, in order.
std::vector<int> survivorsOf(int n, const std::vector<int> &leave) {
  std::vector<int> r;
  for (int p = 0; p < n; p++)
    if (std::find(leave.begin(), leave.end(), p) == leave.end())
      r.push_back(p);
  return r;
}

// Brings g_launchOf to the membership after a step.
void apply(const Step &s) {
  std::vector<int> now;
  for (int p : survivorsOf((int)g_launchOf.size(), s.leave))
    now.push_back(g_launchOf[p]);
  for (int i = 0; i < s.join; i++) now.push_back(g_nextLaunch++);
  g_launchOf = now;
}

void sendEmpty(int pe, int h) {
  void *m = CmiAlloc(sizeof(CmiMessageHeader));
  CmiSetHandler(m, h);
  CmiSyncSendAndFree(pe, sizeof(CmiMessageHeader), m);
}

// The CPU this PE is bound to, -1 if to none or several.
int boundCpu() {
#ifdef __linux__
  cpu_set_t set;
  CPU_ZERO(&set);
  sched_getaffinity(0, sizeof(set), &set);
  for (int c = 0; CPU_COUNT(&set) == 1 && c < CPU_SETSIZE; c++)
    if (CPU_ISSET(c, &set)) return c;
#endif
  return -1;
}

void check() {
  if (g_got != CmiNumPes() * kNsizes || g_bcast != 1) return;
  Red *m = (Red *)CmiAlloc(sizeof(Red));
  CmiSetHandler(m, reportH);
  m->pass = CmiRescalePass();
  m->count = boundCpu();
  CmiSyncSendAndFree(0, sizeof(Red), m);
}

void dataHandler(void *v) {
  Msg *m = (Msg *)v;
  if (m->pass != CmiRescalePass()) die("message of another pass", m->pass, 0);
  if (m->senderPe < 0 || m->senderPe >= CmiNumPes())
    die("sender out of range", m->senderPe, CmiNumPes());
  if (g_launchOf[m->senderPe] != m->senderLaunch)
    die("message from the wrong process", m->senderLaunch, m->senderPe);
  if (m->destLaunch != g_launchPe)
    die("message for another process", m->destLaunch, g_launchPe);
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

void seedInfo(void *, CldPackFn *pfn, int *len, int *queueing, int *priobits,
              unsigned int **prioptr) {
  *pfn = nullptr;
  *len = (int)sizeof(Red);
  *queueing = CQS_QUEUEING_FIFO;
  *priobits = 0;
  *prioptr = nullptr;
}

void createSeed(int handler, int count) {
  Red *m = (Red *)CmiAlloc(sizeof(Red));
  CmiSetHandler(m, handler);
  m->pass = CmiRescalePass();
  m->count = count;
  CldEnqueue(CLD_ANYWHERE, m, seedInfoH);
}

int seedsPerPe() { return g_wave == 0 ? 40 : 4; }

void startWave() {
  g_ranOn.assign(CmiNumPes(), 0);
  for (int i = seedsPerPe() * CmiNumPes(); i > 0; i--) createSeed(seedH, 0);
}

void seedHandler(void *v) {
  Red *m = (Red *)v;
  if (m->pass != CmiRescalePass()) die("seed of another pass", m->pass, 0);
  for (double t = CmiWallTimer(); CmiWallTimer() - t < 2e-4;) {}
  m->count = CmiMyPe();
  CmiSetHandler(m, seedDoneH);
  CmiSyncSendAndFree(0, sizeof(Red), m);
}

void nextStep();
void waveOver(void *) {
  if (++g_wave == 1)
    startWave();
  else
    nextStep();
}

// PE 0: a seed has run
void seedDoneHandler(void *v) {
  g_ranOn[((Red *)v)->count]++;
  CmiFree(v);
  int ran = 0;
  for (int n : g_ranOn) ran += n;
  if (ran < seedsPerPe() * CmiNumPes()) return;
  for (int pe = 0; pe < CmiNumPes(); pe++)
    if (g_ranOn[pe] == 0) die("no seed ran on PE, in wave", pe, g_wave);
  // a margin, for the reports that the seeds have run to arrive
  CcdCallFnAfter((CcdVoidFn)waveOver, nullptr, 30);
}

// PE 0: one report from each PE, and one more for the reduction
void report() {
  if (++g_reported < CmiNumPes() + 1) return;
  g_wave = 0;
  if (g_seeds)
    startWave();
  else
    nextStep();
}
void nextStep() {
  if (CmiRescalePass() == (int)g_steps.size()) {
    CmiPrintf("rescale_shrink: PASS with %d PEs\n", CmiNumPes());
    CmiExit(0);
    return;
  }
  void *m = CmiAlloc(sizeof(CmiMessageHeader));
  CmiSetHandler(m, waitH);
  CmiSyncSendAndFree(0, sizeof(CmiMessageHeader), m);
}
// PE 0: starts the next step once the processes it takes in are there
void waitHandler(void *v) {
  if (!g_noWait &&
      CmiRescaleWaiting() < g_steps[CmiRescalePass()].join + (g_waitOnly ? 1 : 0)) {
    CmiSyncSendAndFree(0, sizeof(CmiMessageHeader), v);
    return;
  }
  CmiFree(v);
  for (int pe = CmiNumPes() - 1; pe >= 0; pe--) sendEmpty(pe, armH);
}
void reportHandler(void *v) {
  const int cpu = ((Red *)v)->count;
  if (g_distinct &&
      (cpu < 0 || std::find(g_cpus.begin(), g_cpus.end(), cpu) != g_cpus.end()))
    die("a PE is unbound, or on the CPU of another: CPU", cpu, 0);
  g_cpus.push_back(cpu);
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

// The message that -queued leaves in its PE's queue at the rescale point. That
// PE tries again when it has handled it. A seed may run on another PE.
void queuedHandler(void *v) {
  Red *m = (Red *)v;
  if (m->pass != CmiRescalePass()) die("queued message of another pass", m->pass, 0);
  const int pe = m->count;
  CmiFree(v);
  sendEmpty(pe, armH);
}

void armHandler(void *v) {
  CmiFree(v);
  const Step &step = g_steps[CmiRescalePass()];
  const std::vector<int> &leave = step.leave;
  std::vector<char> avail(CmiNumPes(), 1);
  for (int p : leave) avail[p] = 0;
  const char *why = CmiRescaleMembershipRefusal();
  if (why != nullptr) {
    if (CmiMyPe() == 0) CmiPrintf("rescale_shrink: refused: %s\n", why);
    if (g_askAnyway) CmiRescaleRequest(avail.data(), CmiNumPes(), 1); // aborts
    if (CmiMyPe() == 0) CmiExit(0);
    return;
  }
  if (g_lateHandler == "handler" && CmiRescalePass() == 0)
    CmiRegisterHandler(queuedHandler);
  if (g_killCoord > 0 && CmiMyPe() == 0) {
    kill(g_killCoord, SIGKILL);
    while (kill(g_killCoord, 0) == 0) usleep(1000); // until expand.sh reaps it
    g_killCoord = 0;
  }
  if (g_stopCoord > 0 && CmiMyPe() == 0) {
    kill(g_stopCoord, SIGSTOP);
    CmiRescaleWaiting(); // asks the coordinator
    g_stopCoord = 0;
  }
  if (g_stopJoin > 0 && CmiMyPe() == 0) kill(g_stopJoin, SIGSTOP);
  if (g_waitExit > 0 && CmiMyPe() == 0)
    while (kill(g_waitExit, 0) == 0) usleep(1000); // until expand.sh reaps it
  g_waitExit = 0;
  if (g_killJoin > 0) {
    // The process that waits dies between the request and the rescale point,
    // which must be postponed. The step is then made without it.
    if (CmiMyPe() == 0) {
      kill(g_killJoin, SIGKILL);
      while (kill(g_killJoin, 0) == 0) usleep(1000); // until expand.sh reaps it
      while (CmiRescaleWaiting() != 0) usleep(1000); // and the coordinator knows
    }
    g_killJoin = 0;
    CmiRescaleRequest(avail.data(), CmiNumPes(),
                      CmiNumPes() - (int)leave.size() + step.join);
    CmiSetRescalePending(1);
    if (ConverseCleanup() != CMI_RESCALE_POSTPONED)
      die("not postponed for the process that has gone", 0, 0);
    g_steps[CmiRescalePass()].join = 0;
  }
  if (g_queuedSeed && CmiMyPe() == g_queued) {
    createSeed(queuedH, CmiMyPe());
  } else if (g_queued >= 0 && CmiMyPe() == g_queued) {
    Red *m = (Red *)CmiAlloc(sizeof(Red));
    CmiSetHandler(m, queuedH);
    m->pass = CmiRescalePass();
    m->count = CmiMyPe();
    if (g_queuedTask)
      CsdTaskEnqueue(m);
    else
      CmiSyncSendAndFree(CmiMyPe(), sizeof(Red), m);
  }
  CmiRescaleRequest(avail.data(), CmiNumPes(),
                    CmiNumPes() - (int)leave.size() + step.join);
  if (g_lateHandler == "point" && step.join > 0)
    CmiRegisterHandler(queuedHandler);
  CmiSetRescalePending(1);
  const int postponed = ConverseCleanup();
  if (g_queued >= 0 && postponed == CMI_RESCALE_POSTPONED) {
    if (CmiMyPe() != g_queued) sendEmpty(CmiMyPe(), armH);
    g_queued = -1;
    return;
  }
  if ((g_seeds || g_queuedSeed) && postponed == CMI_RESCALE_POSTPONED) {
    // a load report of the seed balancer was queued
    sendEmpty(CmiMyPe(), armH);
    return;
  }
  // every queue is empty here, so nothing may postpone this point
  die("the rescale point was postponed", 0, 0);
}

void registerHandler(void *v) {
  CmiFree(v);
  CmiRegisterHandler(queuedHandler);
}

void start(int, char **argv) {
  CmiInitCPUAffinity(argv);
  if (!g_noTopology) CmiInitCPUTopology(argv);
  if (g_onCore && !CmiRescaleJoining() && boundCpu() != CmiMyPe())
    die("not bound to the CPU of its number", boundCpu(), CmiMyPe());
  if (g_checkOptions) {
    int job = 0, own = 0;
    for (int i = 1; argv[i] != nullptr; i++) {
      job += strcmp(argv[i], "-joboption") == 0;
      own += strcmp(argv[i], "-ownoption") == 0;
    }
    if (job != 1 || own != 0) die("-joboption, -ownoption", job, own);
  }
  dataH = CmiRegisterHandler(dataHandler);
  bcastH = CmiRegisterHandler(bcastHandler);
  reportH = CmiRegisterHandler(reportHandler);
  redH = CmiRegisterHandler(redHandler);
  armH = CmiRegisterHandler(armHandler);
  waitH = CmiRegisterHandler(waitHandler);
  queuedH = CmiRegisterHandler(queuedHandler);
  seedH = CmiRegisterHandler(seedHandler);
  seedDoneH = CmiRegisterHandler(seedDoneHandler);
  seedInfoH = CldRegisterInfoFn(seedInfo);
  const int registerH = CmiRegisterHandler(registerHandler);
  if (g_moreHandlers) CmiRegisterHandler(queuedHandler);
  CmiRescaleSetIdentity(g_otherBuild ? "program rescale_shrink\nbuild 2\n"
                                     : "program rescale_shrink\nbuild 1\n");
  if (CmiRescaleJoining()) {
    if (g_joinHandler) sendEmpty(CmiMyPe(), registerH);
    // at the first scheduler poll, which comes after the registration
    if (g_waitHandler)
      CcdCallOnCondition(CcdSCHEDLOOP, [](void *) { CmiRegisterHandler(queuedHandler); },
                         nullptr);
    return;
  }
  const int pass = CmiRescalePass();
  if (g_lateHandler == "start" && pass == 1) CmiRegisterHandler(queuedHandler);
  if (g_startRequest && pass == 0)
    CmiRescaleRequest(nullptr, CmiNumPes(), CmiNumPes() + 1);
  if (pass == 0) {
    g_launchPe = CmiMyPe();
    for (int i = 0; i < CmiNumPes(); i++) g_launchOf.push_back(i);
    g_nextLaunch = CmiNumPes();
  } else {
    if (pass == CmiRescaleFirstPass()) {
      // just joined: repeat the steps of the job so far
      g_launchOf.clear();
      for (int i = 0; i < g_startPes; i++) g_launchOf.push_back(i);
      g_nextLaunch = g_startPes;
      for (int k = 0; k < pass; k++) apply(g_steps[k]);
      g_launchPe = g_launchOf[CmiMyPe()];
      if (CmiMyPe() < CmiRescaleKeptNodes()) die("joined below", CmiMyPe(), 0);
    } else {
      const std::vector<int> was = g_launchOf;
      apply(g_steps[pass - 1]);
      for (int p = 0; p < (int)was.size(); p++) {
        const int now = CmiRescaleNewNode(p);
        const std::vector<int> &l = g_steps[pass - 1].leave;
        const bool left = std::find(l.begin(), l.end(), p) != l.end();
        if (left ? now != -1 : now < 0 || g_launchOf[now] != was[p])
          die("CmiRescaleNewNode", p, now);
      }
    }
    const Step &last = g_steps[pass - 1];
    if (CmiRescaleMembershipChanged() != (!last.leave.empty() || last.join > 0))
      die("CmiRescaleMembershipChanged", CmiRescaleMembershipChanged(), 0);
    if (CmiRescaleKeptNodes() != CmiNumPes() - g_steps[pass - 1].join)
      die("CmiRescaleKeptNodes", CmiRescaleKeptNodes(), CmiNumPes());
  }
  if ((int)g_launchOf.size() != CmiNumPes() ||
      CmiNumNodes() != CmiNumPes() || CmiMyNode() != CmiMyPe() ||
      CmiMyPartitionSize() != CmiNumNodes())
    die("PE count", (int)g_launchOf.size(), CmiNumPes());
  if (g_launchOf[CmiMyPe()] != g_launchPe) die("my PE", g_launchPe, 0);
  if (!g_noTopology &&
      (!CmiCpuTopologyEnabled() || CmiNumPhysicalNodes() != 1 ||
       !CmiPeOnSamePhysicalNode(0, CmiNumPes() - 1)))
    die("topology: hosts, PEs of host 0", CmiNumPhysicalNodes(),
        CmiNumPesOnPhysicalNode(0));
  if (g_dies >= 0 && pass == (int)g_steps.size()) {
    if (g_launchPe != g_dies) for (;;) sleep(1);
    if (g_dieKilled) kill(getpid(), SIGKILL);
    CmiAbort("asked to die");
  }
  g_got = g_bcast = g_reported = 0;
  g_cpus.clear();

  for (int pe = 0; pe < CmiNumPes(); pe++)
    for (int k = 0; k < kNsizes; k++) {
      Msg *m = (Msg *)CmiAlloc(kSizes[k]);
      memset((char *)m + sizeof(CmiMessageHeader), g_launchPe + pass,
             kSizes[k] - sizeof(CmiMessageHeader));
      CmiSetHandler(m, dataH);
      m->pass = pass;
      m->senderLaunch = g_launchPe;
      m->senderPe = CmiMyPe();
      m->destLaunch = g_launchOf[pe];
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
  for (int i = 1; i < argc && argv[i][0] != '-' &&
                  (argv[i][0] != '+' || isdigit(argv[i][1])); i++) {
    Step s = {{}, 0};
    char *plus = strchr(argv[i], '+');
    if (plus != nullptr) {
      s.join = atoi(plus + 1);
      *plus = '\0';
    }
    for (char *t = strtok(argv[i], ","); t != nullptr; t = strtok(nullptr, ","))
      s.leave.push_back(atoi(t));
    g_steps.push_back(s);
  }
  for (int i = 1; i < argc; i++)
    if (strncmp(argv[i], "-start=", 7) == 0) g_startPes = atoi(argv[i] + 7);
  for (int i = 1; i < argc; i++)
    if (strncmp(argv[i], "-killcoord=", 11) == 0)
      g_killCoord = atoi(argv[i] + 11);
    else if (strncmp(argv[i], "-stopcoord=", 11) == 0)
      g_stopCoord = atoi(argv[i] + 11);
    else if (strncmp(argv[i], "-killjoin=", 10) == 0)
      g_killJoin = atoi(argv[i] + 10);
    else if (strncmp(argv[i], "-queued=", 8) == 0)
      g_queued = atoi(argv[i] + 8);
    else if (strncmp(argv[i], "-queuedtask=", 12) == 0) {
      g_queued = atoi(argv[i] + 12);
      g_queuedTask = true;
    } else if (strncmp(argv[i], "-queuedseed=", 12) == 0) {
      g_queued = atoi(argv[i] + 12);
      g_queuedSeed = true;
    } else if (strcmp(argv[i], "-seeds") == 0)
      g_seeds = true;
    else if (strncmp(argv[i], "-waitexit=", 10) == 0)
      g_waitExit = atoi(argv[i] + 10);
    else if (strcmp(argv[i], "-waitonly") == 0)
      g_waitOnly = true;
    else if (strcmp(argv[i], "-otherbuild") == 0)
      g_otherBuild = true;
    else if (strcmp(argv[i], "-otherpackets") == 0) {
      const char *job = getenv("LCI_ATTR_PACKET_SIZE"); // LCI's default is 8192
      setenv("LCI_ATTR_PACKET_SIZE",
             std::to_string(2 * (job ? atoi(job) : 8192)).c_str(), 1);
    } else if (strcmp(argv[i], "-otherprovider") == 0)
      setenv("FI_PROVIDER", "sockets", 1);
    else if (strcmp(argv[i], "-providerhint") == 0)
      setenv("LCI_ATTR_OFI_PROVIDER_NAME", "tcp", 1);
    else if (strcmp(argv[i], "-morehandlers") == 0)
      g_moreHandlers = true;
    else if (strcmp(argv[i], "-nowait") == 0)
      g_noWait = true;
    else if (strncmp(argv[i], "-latehandler=", 13) == 0)
      g_lateHandler = argv[i] + 13;
    else if (strcmp(argv[i], "-startrequest") == 0)
      g_startRequest = true;
    else if (strcmp(argv[i], "-joinhandler") == 0)
      g_joinHandler = true;
    else if (strcmp(argv[i], "-waithandler") == 0)
      g_waitHandler = true;
    else if (strcmp(argv[i], "-notopology") == 0)
      g_noTopology = true;
    else if (strcmp(argv[i], "-checkoptions") == 0)
      g_checkOptions = true;
    else if (strncmp(argv[i], "-stopjoin=", 10) == 0)
      g_stopJoin = atoi(argv[i] + 10);
    else if (strcmp(argv[i], "-askanyway") == 0)
      g_askAnyway = true;
    else if (strcmp(argv[i], "-distinct") == 0)
      g_distinct = true;
    else if (strncmp(argv[i], "-die=", 5) == 0) {
      g_dieKilled = strncmp(argv[i] + 5, "kill:", 5) == 0;
      g_dies = atoi(strrchr(argv[i], ':') + 1);
    } else if (strcmp(argv[i], "-oncore") == 0)
      g_onCore = true;
  ConverseInitRescalable(argc, argv, (CmiStartFn)start);
  printf("rescale_shrink: launch PE %d left after rescale %d\n", g_launchPe,
         CmiRescalePass());
  return 0;
}
