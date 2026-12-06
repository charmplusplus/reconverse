// +setcpuaffinity places each process's PEs within the CPUs the process was
// started on (reconverse#347), when those CPUs are on enough cores for them.
// When a launcher binds the processes (srun --cpu-bind, taskset, numactl,
// mpirun), it has already chosen those CPUs. Before this, the PEs were spread
// over every CPU of the host the job may use, so they could land outside
// their process's CPUs, on CPUs given to another process.
//
// main() can first narrow its own mask, as taskset would, to CPUs on the last
// N cores of the host, as hwloc sees the host (a cgroup limits it):
//   --cores N        the last hardware thread of each of those cores;
//   --whole-cores N  every hardware thread of those cores;
//   --mixed-cores N  every hardware thread of all but the last of them, and
//                    the last hardware thread of that one (on a host with 2
//                    threads per core, a mask that is neither).
// The last cores and the last thread of each, because placement over the
// whole host starts from the first ones. Every process of a run on one host
// narrows to the same CPUs, whatever masks the launcher gave them. When that
// would leave the whole host, the run is skipped (exit 77). hwloc reads
// HWLOC_XMLFILE, so with HWLOC_THISSYSTEM=1 a host without hardware threads
// can stand in for one with them.
//
// Every PE calls CmiInitCPUAffinity, which is given +setcpuaffinity, and
// reports its CPU, its core, its host and its process's mask to PE 0. PE 0
// groups the PEs of processes on one host started on the same CPUs, and
// checks that every PE is bound to exactly one CPU and, for each group:
//   - with no more PEs than cores in the mask (a core counts once however
//     many of its hardware threads the mask holds), every PE is inside the
//     mask and no two share a core;
//   - with more PEs than that, the PEs are placed as if the processes were
//     not bound: no core and no CPU has more than its share of the cores and
//     CPUs the processes had before narrowing, and the mask holds no more of
//     the PEs than that placement allows (with PEs that fit the host's cores,
//     one per core of the mask), so the PEs did not follow the mask. The
//     shares depend on the masks the launcher gave; the count inside does
//     not.
// Cores are told apart by their first CPU, which is the same in every
// process on a host.
//
// A failure ends the run on every process (CmiExit(1)), so that a launcher
// that does not stop the others when one fails still returns.
//
// Without sched_getaffinity (macOS, Windows) or hwloc there is nothing to
// check, and the test only checks that the run starts and exits.
#include "converse.h"
#include "converse_config.h" // RECONVERSE_ENABLE_CPU_AFFINITY; converse.h does not expose it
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
#if defined(__linux__) && defined(CPU_SETSIZE) &&                              \
    defined(RECONVERSE_ENABLE_CPU_AFFINITY)
#define START_MASK_CHECK 1
#include "hwloc.h"
#else
#define START_MASK_CHECK 0
#endif

#if START_MASK_CHECK
static hwloc_topology_t topo;
static cpu_set_t processMask; // the process's mask in main(), after narrowing
static cpu_set_t launchMask;  // the same, before narrowing
static cpu_set_t launchCores; // the first CPU of each core of launchMask
static int maskCores;         // cores holding a CPU of processMask
static int hostCores, hostCpus; // in the topology hwloc gives this process

// The core holding OS CPU `cpu`, named by its first CPU; the CPU itself when
// hwloc knows no core for it.
static int coreOf(int cpu) {
  hwloc_obj_t pu = hwloc_get_pu_obj_by_os_index(topo, (unsigned)cpu);
  hwloc_obj_t core =
      pu != nullptr ? hwloc_get_ancestor_obj_by_type(topo, HWLOC_OBJ_CORE, pu)
                    : nullptr;
  return core != nullptr && core->cpuset != nullptr
             ? hwloc_bitmap_first(core->cpuset)
             : cpu;
}

static cpu_set_t coresOf(const cpu_set_t &mask) {
  cpu_set_t cores;
  CPU_ZERO(&cores);
  for (int c = 0; c < CPU_SETSIZE; c++)
    if (CPU_ISSET(c, &mask))
      CPU_SET(coreOf(c), &cores);
  return cores;
}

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
  int core;  // the core holding cpu, named by its first CPU
  int maskCores; // cores holding a CPU of mask
  int hostCores, hostCpus; // as the PE's process sees its host
  char host[64];
#if START_MASK_CHECK
  cpu_set_t mask;        // the PE's process's mask in main()
  cpu_set_t launchMask;  // the same, before narrowing
  cpu_set_t launchCores; // the first CPU of each core of launchMask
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
    cpu_set_t mask;        // the processes' mask
    cpu_set_t launch;      // the union of their masks before narrowing
    cpu_set_t launchCores; // the cores of launch, by first CPU
    int maskCores = 0, hostCores = 0, hostCpus = 0;
    std::map<int, int> perCpu;  // PEs bound to each CPU
    std::map<int, int> perCore; // PEs bound to each core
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
      g.maskCores = r.maskCores;
      g.hostCores = r.hostCores;
      g.hostCpus = r.hostCpus;
      CPU_ZERO(&g.launch);
      CPU_ZERO(&g.launchCores);
    }
    CPU_OR(&g.launch, &g.launch, &r.launchMask);
    CPU_OR(&g.launchCores, &g.launchCores, &r.launchCores);
    g.perCpu[r.cpu]++;
    g.perCore[r.core]++;
    g.pes++;
  }
  for (const auto &entry : groups) {
    const std::string &host = entry.first.first;
    const std::string &mask = entry.first.second;
    const Group &g = entry.second;
    // Enough cores: the PEs stay in the mask, one per core. Too few: they
    // are placed as if the processes were not bound, over the CPUs they had
    // before narrowing.
    const bool inMask = g.pes <= g.maskCores;
    const int cores = inMask ? g.maskCores : CPU_COUNT(&g.launchCores);
    const int cpus = inMask ? CPU_COUNT(&g.mask) : CPU_COUNT(&g.launch);
    const int coreShare = (g.pes + cores - 1) / cores;
    const int cpuShare = (g.pes + cpus - 1) / cpus;
    for (const auto &c : g.perCpu) {
      if (inMask && !CPU_ISSET(c.first, &g.mask)) {
        fprintf(stderr,
                "start_mask_affinity: on %s, %d PE(s) of processes started "
                "on CPUs %s are bound to CPU %d, outside them\n",
                host.c_str(), c.second, mask.c_str(), c.first);
        failures++;
      }
      if (c.second > cpuShare) {
        fprintf(stderr,
                "start_mask_affinity: on %s, %d PEs of processes started on "
                "CPUs %s are bound to CPU %d; %d PEs on %d CPUs allow at "
                "most %d per CPU\n",
                host.c_str(), c.second, mask.c_str(), c.first, g.pes, cpus,
                cpuShare);
        failures++;
      }
    }
    for (const auto &c : g.perCore) {
      if (c.second > coreShare) {
        fprintf(stderr,
                "start_mask_affinity: on %s, %d PEs of processes started on "
                "CPUs %s are bound to core %d; %d PEs on %d cores allow at "
                "most %d per core\n",
                host.c_str(), c.second, mask.c_str(), c.first, g.pes, cores,
                coreShare);
        failures++;
      }
    }
    // A group that falls back is placed as if it were not bound, which does
    // not follow the mask. PEs that fit the host's cores then get a core
    // each (the package branch too, when the processes divide the packages
    // evenly, as here), so the mask holds at most one per core of it; PEs
    // that fit the host's CPUs get a CPU each. More inside the mask means
    // the PEs followed it after all.
    if (!inMask) {
      int inside = 0;
      for (const auto &c : g.perCpu)
        if (CPU_ISSET(c.first, &g.mask))
          inside += c.second;
      const int allowed = g.pes <= g.hostCores  ? g.maskCores
                          : g.pes <= g.hostCpus ? CPU_COUNT(&g.mask)
                                                : g.pes;
      if (inside > allowed) {
        fprintf(stderr,
                "start_mask_affinity: on %s, %d of the %d PEs of processes "
                "started on CPUs %s are inside them, more than the %d that "
                "placing them as if not bound allows\n",
                host.c_str(), inside, g.pes, mask.c_str(), allowed);
        failures++;
      }
    }
    printf("start_mask_affinity: %s, CPUs %s (%d core(s)): %d PEs on %zu "
           "distinct cores%s\n",
           host.c_str(), mask.c_str(), g.maskCores, g.pes, g.perCore.size(),
           inMask ? "" : " (more PEs than cores: placed as if not bound)");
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
  printf("start_mask_affinity: no per-thread CPU masks or no hwloc on this "
         "platform; %d PEs started\n",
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
  m->core = coreOf(m->cpu);
  m->maskCores = maskCores;
  m->hostCores = hostCores;
  m->hostCpus = hostCpus;
  if (gethostname(m->host, sizeof(m->host) - 1) != 0)
    strcpy(m->host, "unknown");
  m->mask = processMask;
  m->launchMask = launchMask;
  m->launchCores = launchCores;
#endif
  CmiSetHandler(m, CpvAccess(reportIdx));
  CmiSyncSendAndFree(0, sizeof(Report), m);
}

int main(int argc, char **argv) {
  // --cores N, --whole-cores N and --mixed-cores N are ours, not
  // Converse's: take them out of argv first.
  enum { ONE_THREAD, WHOLE, MIXED } mode = ONE_THREAD;
  int last = 0;
  for (int i = 1; i < argc; i++) {
    const bool cores = strcmp(argv[i], "--cores") == 0;
    const bool whole = strcmp(argv[i], "--whole-cores") == 0;
    const bool mixed = strcmp(argv[i], "--mixed-cores") == 0;
    if ((cores || whole || mixed) && i + 1 < argc) {
      last = atoi(argv[i + 1]);
      mode = whole ? WHOLE : mixed ? MIXED : ONE_THREAD;
      for (int j = i; j + 2 <= argc; j++)
        argv[j] = argv[j + 2];
      argc -= 2;
      break;
    }
  }
#if START_MASK_CHECK
  if (hwloc_topology_init(&topo) != 0 || hwloc_topology_load(topo) != 0) {
    fprintf(stderr, "start_mask_affinity: hwloc could not load the topology\n");
    return 1;
  }
  // The host's cores, by first CPU, each with its CPUs in OS order.
  hwloc_const_cpuset_t root = hwloc_get_root_obj(topo)->cpuset;
  std::map<int, std::vector<int>> hostCoreCpus;
  for (int c = hwloc_bitmap_first(root); c != -1; c = hwloc_bitmap_next(root, c))
    hostCoreCpus[coreOf(c)].push_back(c);
  hostCores = (int)hostCoreCpus.size();
  hostCpus = hwloc_bitmap_weight(root);

  if (sched_getaffinity(0, sizeof(processMask), &processMask) != 0) {
    perror("start_mask_affinity: sched_getaffinity");
    return 1;
  }
  launchMask = processMask;
  launchCores = coresOf(launchMask);
  if (last > 0) {
    cpu_set_t narrowed;
    CPU_ZERO(&narrowed);
    int kept = 0;
    // From the last core back: under --mixed-cores, the first core taken
    // (the last of the host) gives one thread and the others all of theirs.
    for (auto it = hostCoreCpus.rbegin(); it != hostCoreCpus.rend() && kept < last;
         ++it, ++kept) {
      if (mode == WHOLE || (mode == MIXED && kept > 0))
        for (int c : it->second)
          CPU_SET(c, &narrowed);
      else
        CPU_SET(it->second.back(), &narrowed);
    }
    if (kept < last || CPU_COUNT(&narrowed) == hostCpus) {
      printf("start_mask_affinity: skipped: the host has %d core(s) and %d "
             "CPU(s), so narrowing to %s of its last %d cores %s\n",
             hostCores, hostCpus,
             mode == WHOLE   ? "every CPU"
             : mode == MIXED ? "a mix of the CPUs"
                             : "one CPU of each",
             last, kept < last ? "is not possible" : "would leave the whole host");
      return 77;
    }
    if (sched_setaffinity(0, sizeof(narrowed), &narrowed) != 0) {
      perror("start_mask_affinity: sched_setaffinity");
      return 1;
    }
    processMask = narrowed;
  }
  const cpu_set_t maskCoreSet = coresOf(processMask);
  maskCores = CPU_COUNT(&maskCoreSet);
#else
  (void)mode;
  if (last > 0) {
    printf("start_mask_affinity: skipped: no per-thread CPU masks or no hwloc "
           "on this platform\n");
    return 77;
  }
#endif
  ConverseInit(argc, argv, mymain);
  return 0;
}
