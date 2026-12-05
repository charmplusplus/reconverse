// +setcpuaffinity places each process's PEs within the CPUs the process was
// started on (reconverse#347). When a launcher binds the processes (srun
// --cpu-bind, taskset, numactl, mpirun), it has already chosen those CPUs.
// Before this, the PEs were spread over every CPU of the host the job may
// use, so they could land outside their process's CPUs, on CPUs given to
// another process.
//
// main() can first narrow its own mask, as taskset would: --last-cpus N binds
// the process to the last N CPUs of the mask it started with. The last ones,
// because placement over the whole host starts from the first ones. If the
// process has N CPUs or fewer, N would not narrow anything, and the run is
// skipped (exit 77).
//
// Every PE calls CmiInitCPUAffinity, which is given +setcpuaffinity, and
// reports its CPU, its host and its process's mask to PE 0. PE 0 groups the
// PEs of processes on one host started on the same CPUs, and checks that
// every PE is bound to exactly one CPU and, for each group:
//   - with no more PEs than CPUs in the mask, every PE is inside the mask and
//     no two share a CPU;
//   - with more PEs than CPUs, the PEs are placed as if the processes were
//     not bound: no CPU has more than its share of the CPUs the processes had
//     before --last-cpus.
// Processes started with the same mask divide it: Open MPI binds each process
// to a whole socket when it starts more than two, and --last-cpus gives every
// process of a run the same mask.
//
// A failure ends the run on every process (CmiExit(1)), so that a launcher
// that does not stop the others when one fails still returns.
//
// Without sched_getaffinity (macOS, Windows) there is nothing to check, and
// the test only checks that the run starts and exits.
#include "converse.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <utility>
#include <vector>

#if defined(__linux__)
#include <sched.h>
#include <unistd.h>
#endif
#if defined(__linux__) && defined(CPU_SETSIZE)
#define START_MASK_CHECK 1
#else
#define START_MASK_CHECK 0
#endif

#if START_MASK_CHECK
static cpu_set_t processMask; // the process's mask in main(), after --last-cpus
static cpu_set_t launchMask;  // the process's mask in main(), before --last-cpus

static std::string maskString(const cpu_set_t &mask) {
  std::string s;
  for (int c = 0; c < CPU_SETSIZE; c++) {
    if (!CPU_ISSET(c, &mask))
      continue;
    int last = c;
    while (last + 1 < CPU_SETSIZE && CPU_ISSET(last + 1, &mask))
      last++;
    if (!s.empty())
      s += ",";
    s += std::to_string(c);
    if (last > c)
      s += "-" + std::to_string(last);
    c = last;
  }
  return s.empty() ? "(empty)" : s;
}
#endif

struct Report {
  CmiMessageHeader header;
  int pe;
  int node;
  int ncpus; // CPUs the PE's thread is bound to
  int cpu;   // the first of them
  char host[64];
#if START_MASK_CHECK
  cpu_set_t mask;       // the PE's process's mask in main()
  cpu_set_t launchMask; // the same, before --last-cpus narrowed it
#endif
};

struct ExitMsg {
  CmiMessageHeader header;
};

CpvDeclare(int, reportIdx);
CpvDeclare(int, exitIdx);
CpvDeclare(int, reports);
static std::vector<Report> received; // PE 0 only

static void check_and_exit() {
#if START_MASK_CHECK
  int failures = 0;
  struct Group {
    cpu_set_t mask;    // the processes' mask
    cpu_set_t launch;  // the union of their masks before --last-cpus
    std::map<int, int> perCpu; // PEs bound to each CPU
    int pes = 0;
  };
  // PEs of processes on one host with the same mask.
  std::map<std::pair<std::string, std::string>, Group> groups;
  for (const Report &r : received) {
    if (r.ncpus != 1) {
      fprintf(stderr,
              "start_mask_affinity: PE %d (process %d on %s) is bound to %d "
              "CPUs, not one\n",
              r.pe, r.node, r.host, r.ncpus);
      failures++;
      continue;
    }
    Group &g = groups[std::make_pair(std::string(r.host), maskString(r.mask))];
    if (g.pes == 0) {
      g.mask = r.mask;
      CPU_ZERO(&g.launch);
    }
    CPU_OR(&g.launch, &g.launch, &r.launchMask);
    g.perCpu[r.cpu]++;
    g.pes++;
  }
  for (const auto &entry : groups) {
    const std::string &host = entry.first.first;
    const std::string &mask = entry.first.second;
    const Group &g = entry.second;
    const int ncpus = CPU_COUNT(&g.mask);
    // Enough CPUs: the PEs stay in the mask, one per CPU. Too few: they are
    // placed as if the processes were not bound, over the CPUs they started
    // with before --last-cpus.
    const bool inMask = g.pes <= ncpus;
    const int spread = inMask ? ncpus : CPU_COUNT(&g.launch);
    const int share = (g.pes + spread - 1) / spread;
    for (const auto &c : g.perCpu) {
      if (inMask && !CPU_ISSET(c.first, &g.mask)) {
        fprintf(stderr,
                "start_mask_affinity: on %s, %d PE(s) of processes started "
                "on CPUs %s are bound to CPU %d, outside them\n",
                host.c_str(), c.second, mask.c_str(), c.first);
        failures++;
      }
      if (c.second > share) {
        fprintf(stderr,
                "start_mask_affinity: on %s, %d PEs of processes started on "
                "CPUs %s are bound to CPU %d; %d PEs on %d CPUs allow at "
                "most %d per CPU\n",
                host.c_str(), c.second, mask.c_str(), c.first, g.pes, spread,
                share);
        failures++;
      }
    }
    printf("start_mask_affinity: %s, CPUs %s: %d PEs on %zu distinct CPUs%s\n",
           host.c_str(), mask.c_str(), g.pes, g.perCpu.size(),
           inMask ? "" : " (more PEs than CPUs: placed as if not bound)");
  }
  if (failures != 0) {
    fprintf(stderr, "start_mask_affinity: %d placement error(s)\n", failures);
    fflush(stdout);
    fflush(stderr);
    CmiExit(1); // every PE aborts
    return;
  }
  printf("start_mask_affinity: all %d PEs are placed as expected\n",
         CmiNumPes());
#else
  printf("start_mask_affinity: no per-thread CPU masks on this platform; %d "
         "PEs started\n",
         CmiNumPes());
#endif
  printf("All tests passed\n");
  fflush(stdout);
  ExitMsg *e = (ExitMsg *)CmiAlloc(sizeof(ExitMsg));
  e->header.messageSize = sizeof(ExitMsg);
  CmiSetHandler(e, CpvAccess(exitIdx));
  CmiSyncBroadcastAllAndFree(sizeof(ExitMsg), e);
}

static void report_handler(void *vmsg) {
  received.push_back(*(Report *)vmsg);
  CmiFree(vmsg);
  if (++CpvAccess(reports) == CmiNumPes())
    check_and_exit();
}

static void exit_handler(void *vmsg) {
  CmiFree(vmsg);
  CsdExitScheduler();
}

static void mymain(int argc, char **argv) {
  CpvInitialize(int, reportIdx);
  CpvInitialize(int, exitIdx);
  CpvInitialize(int, reports);
  CpvAccess(reports) = 0;
  CpvAccess(reportIdx) = CmiRegisterHandler(report_handler);
  CpvAccess(exitIdx) = CmiRegisterHandler(exit_handler);

  CmiInitCPUAffinity(argv);

  Report *m = (Report *)CmiAlloc(sizeof(Report));
  memset((char *)m + sizeof(CmiMessageHeader), 0,
         sizeof(Report) - sizeof(CmiMessageHeader));
  m->header.messageSize = sizeof(Report);
  m->pe = CmiMyPe();
  m->node = CmiMyNode();
#if START_MASK_CHECK
  cpu_set_t mine;
  if (sched_getaffinity(0, sizeof(mine), &mine) != 0)
    CmiAbort("start_mask_affinity: sched_getaffinity failed on PE %d",
             CmiMyPe());
  m->ncpus = CPU_COUNT(&mine);
  m->cpu = -1;
  for (int c = 0; c < CPU_SETSIZE && m->cpu < 0; c++)
    if (CPU_ISSET(c, &mine))
      m->cpu = c;
  if (gethostname(m->host, sizeof(m->host) - 1) != 0)
    strcpy(m->host, "unknown");
  m->mask = processMask;
  m->launchMask = launchMask;
#endif
  CmiSetHandler(m, CpvAccess(reportIdx));
  CmiSyncSendAndFree(0, sizeof(Report), m);
}

int main(int argc, char **argv) {
  // --last-cpus N is ours, not Converse's: take it out of argv first.
  int last = 0;
  for (int i = 1; i < argc; i++) {
    if (strcmp(argv[i], "--last-cpus") == 0 && i + 1 < argc) {
      last = atoi(argv[i + 1]);
      for (int j = i; j + 2 <= argc; j++)
        argv[j] = argv[j + 2];
      argc -= 2;
      break;
    }
  }
#if START_MASK_CHECK
  if (sched_getaffinity(0, sizeof(processMask), &processMask) != 0) {
    perror("start_mask_affinity: sched_getaffinity");
    return 1;
  }
  launchMask = processMask;
  if (last > 0) {
    if (CPU_COUNT(&processMask) <= last) {
      printf("start_mask_affinity: skipped: the process has %d CPUs (%s), so "
             "the last %d are not a subset\n",
             CPU_COUNT(&processMask), maskString(processMask).c_str(), last);
      return 77;
    }
    cpu_set_t narrowed;
    CPU_ZERO(&narrowed);
    int kept = 0;
    for (int c = CPU_SETSIZE - 1; c >= 0 && kept < last; c--)
      if (CPU_ISSET(c, &processMask)) {
        CPU_SET(c, &narrowed);
        kept++;
      }
    if (sched_setaffinity(0, sizeof(narrowed), &narrowed) != 0) {
      perror("start_mask_affinity: sched_setaffinity");
      return 1;
    }
    processMask = narrowed;
  }
#else
  if (last > 0) {
    printf("start_mask_affinity: skipped: no per-thread CPU masks on this "
           "platform\n");
    return 77;
  }
#endif
  ConverseInit(argc, argv, mymain);
  return 0;
}
