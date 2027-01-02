// No-restart shrink/expand: the entry point ConverseInitRescalable and the
// rescale point ConverseCleanup, which jumps back to it. A rescale keeps
// every process, removes some of them or takes in processes started later. See doc/internals/rescale.md.

#include "converse_internal.h"

#if CMK_SHRINK_EXPAND

#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <dlfcn.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#elif defined(__linux__)
#include <link.h>
#endif

#include <algorithm>
#include <string>
#include <vector>

#include "comm_backend/comm_backend.h"
#include "join.h"
#include "scheduler.h"

int CthIsMainThread(CthThread t); // threads.cpp
extern int quietMode, quietModeRequested; // convcore.cpp

bool _Cmi_rescaleMembershipChanged = false;

// The entries of the rescale point's allreduce, and of ConverseExit's vote.
enum {
  kSent,          // active messages sent to another process
  kArrived,       // ... and arrived from one
  kAtPoint,       // 1 at the rescale point, 0 in ConverseExit
  kOpenPe,        // open PE reduction slots
  kOpenNode,      // open node reduction slots
  kPeCount,       // PE reduction ids handed out (low bits), and its square
  kPeCountSq,
  kNodeCount,     // node reduction ids handed out (low bits), and its square
  kNodeCountSq,
  kReqCount,      // list reduction ids handed out (low bits), and its square
  kReqCountSq,
  kPlan,          // the requested change (planHash), and its square
  kPlanSq,
  kQueued,        // queues that hold a message, if the membership changes
  kGone,          // processes that were to join and no longer wait
  kVoteLen
};
// The layer above's entries follow (CmiRescaleSetPointCheck). The vote always
// has room for all of them, so the rescale point and ConverseExit sum the
// same length.
const int kVoteTotal = kVoteLen + CMI_RESCALE_POINT_MAX;

namespace {

// The place in ConverseInitRescalable that the rescale point jumps back to.
jmp_buf g_landing;
CmiRescaleResumeFn g_resumeHook = nullptr;

// A rescale is pending on this process. It stays set when the rescale point
// is postponed.
bool g_pending = false;
// PE 0 has printed the postponement warning for the current request.
bool g_postponeWarned = false;

// The requested membership change. g_survivors[i] is the current node of the
// process that becomes node i, in increasing order; empty for a no-op rescale.
// g_joining processes that wait at the coordinator take the numbers after them.
std::vector<int> g_survivors;
int g_joining = 0;
// The last membership change: old node -> new node, -1 for one that left.
std::vector<int> g_newNodeOf;
// The number of processes that stayed at the last membership change.
int g_keptNodes = 0;

// The value of +coordinator, empty without it, and whether +newcomer is given.
std::string g_coordinator;
std::string g_arguments; // the command line, if there is a coordinator
std::string g_identity;  // CmiRescaleSetIdentity
bool g_newcomer = false;
// The survivor pass on which this process joined, 0 if it was there at the
// start.
int g_firstPass = 0;

// A 20-bit hash of the requested change, 0 for a no-op.
long planHash() {
  unsigned long h = (unsigned long)g_joining;
  for (int n : g_survivors) h = (h * 31 + (unsigned long)n + 1) % 1000003;
  return (long)h;
}

// How long the flush may run, counted from the end of its first round.
const double kFlushLimitSeconds = 120.0;

// The layer above's check (CmiRescaleSetPointCheck).
struct PointEntry {
  int kind;
  char name[32];
};
PointEntry g_pointEntries[CMI_RESCALE_POINT_MAX];
int g_pointEntryCount = 0;
CmiRescalePointCheckFn g_pointCheck = nullptr;

// The low 20 bits of a reduction count enter the allreduce. See
// doc/internals/rescale.md, "Reductions and postponement".
const long kCounterMask = (1L << 20) - 1;

// Read from the command line by CmiRescaleStartupRefusal: the options ask for
// the +ipc pool, and for more than one partition.
bool g_ipcAsked = false;
bool g_partitionsAsked = false;
// The option given was +ipcmode without +ipc, and +replicas, so the reason
// names it.
bool g_ipcByMode = false;
bool g_partitionsByReplicas = false;
// CmiMakeIpcManager was called in this rescalable run.
bool g_poolMade = false;
// The layer above builds a shared-memory pool in its start function
// (CMK_USE_SHMEM, Charm++'s --enable-shmem).
#ifdef CMK_USE_SHMEM
const bool kShmemBuild = true;
#else
const bool kShmemBuild = false;
#endif

// The index of opt in argv, or -1.
int argIndex(char **argv, const char *opt) {
  for (int i = 0; argv[i] != nullptr; i++)
    if (strcmp(argv[i], opt) == 0) return i;
  return -1;
}

// Whether argv holds the integer option opt, matched as CmiGetArgIntDesc
// matches it ("opt N", "opt=N", "optN", with N read by %i); *value is N, or 0
// when N is missing or not a number. argv is not changed.
bool peekIntArg(char **argv, const char *opt, int *value) {
  const size_t len = strlen(opt);
  for (int i = 0; argv[i] != nullptr; i++) {
    if (strncmp(argv[i], opt, len) != 0) continue;
    const char c = argv[i][len];
    const char *text;
    if (c == 0)
      text = argv[i + 1];
    else if (c == '=')
      text = &argv[i][len + 1];
    else if (c == '-' || c == '+' || (c >= '0' && c <= '9'))
      text = &argv[i][len];
    else
      continue;
    if (text == nullptr || sscanf(text, "%i", value) < 1) *value = 0;
    return true;
  }
  return false;
}

#define RESCALABLE_RUN "a rescalable run (+rescalable, ConverseInitRescalable)"

// Whether N values with this sum and sum of squares are all equal: they are
// exactly when the sum is N m and the sum of squares is N m^2.
bool allEqual(long sum, long sumSq, long N) {
  if (sum % N != 0) return false;
  const long m = sum / N;
  return sumSq == N * m * m;
}

// Writes into why the first entry of the layer above's check that fails, or
// leaves why empty. c holds the job-wide sums of the entries.
void pointCheckFailure(const long *c, char *why, size_t len) {
  int at = 0;
  for (int i = 0; i < g_pointEntryCount; i++) {
    const PointEntry &e = g_pointEntries[i];
    if (e.kind == CMI_RESCALE_POINT_OPEN) {
      if (c[at] != 0) {
        snprintf(why, len, "%s: %ld open", e.name, c[at]);
        return;
      }
      at += 1;
    } else {
      if (c[at] != c[at + 1]) {
        snprintf(why, len, "%s: %ld sent, %ld done", e.name, c[at],
                 c[at + 1]);
        return;
      }
      at += 2;
    }
  }
}

} // namespace

const char *CmiRescaleRefusal(void) {
  if (!_Cmi_rescalable)
    return "this run was not started with ConverseInitRescalable (Charm++: "
           "+rescalable)";
  if (g_ipcAsked || CmiIpcRequested())
    return g_ipcByMode
               ? RESCALABLE_RUN " cannot be combined with +ipcmode: drop one "
                                "of the two options, or give +ipcmode off"
               : RESCALABLE_RUN " cannot be combined with +ipc: drop one of "
                                "the two options";
  if (kShmemBuild)
    return RESCALABLE_RUN " cannot be combined with a build with "
                          "CMK_USE_SHMEM (Charm++'s --enable-shmem), whose "
                          "shared-memory pool the layer above builds: use a "
                          "build without --enable-shmem, or start the run "
                          "without +rescalable";
  if (g_poolMade || CsvAccess(coreIpcManager_) != nullptr)
    return RESCALABLE_RUN " cannot be combined with a shared-memory pool "
                          "(CmiMakeIpcManager): start the run without "
                          "+rescalable";
  if (CmiSchedulerIsRandomized())
    return RESCALABLE_RUN " cannot be combined with +randomized_msgq: drop "
                          "one of the two options";
  if (g_partitionsAsked || _partitionInfo.numPartitions > 1)
    return g_partitionsByReplicas
               ? RESCALABLE_RUN " cannot be combined with +replicas: drop one "
                                "of the two options"
               : RESCALABLE_RUN " cannot be combined with +partitions: drop "
                                "one of the two options";
  if (CmiNumNodes() > 1 && !comm_backend::canAllreduce())
    return RESCALABLE_RUN " of more than one process cannot be combined with "
                          "a communication backend without allreduce (LCW): "
                          "use the LCI backend, or start the run without "
                          "+rescalable";
  return nullptr;
}

// Called on every process at the same point of startup. If the run cannot
// rescale, process 0 prints the reason to stderr and every process exits with
// status 1.
void CmiRescaleRefuseAtStartup(void) {
  const char *why = CmiRescaleRefusal();
  if (why == nullptr) return;
  if (comm_backend::getMyNodeId() == 0) CmiError("Error: %s\n", why);
  CmiStartupExit();
}

// ConverseInit, first pass, before the partitions are created: reads +ipc,
// +noipc, +ipcmode, +partitions and +replicas without removing them from
// argv, matching each as its parser does, then refuses as
// CmiRescaleRefuseAtStartup does.
void CmiRescaleStartupRefusal(char **argv) {
  if (!_Cmi_rescalable) return;
  const int mode = argIndex(argv, "+ipcmode");
  const char *modeArg = mode >= 0 ? argv[mode + 1] : nullptr;
  const bool modeOff = modeArg != nullptr && (strcmp(modeArg, "off") == 0 ||
                                              strcmp(modeArg, "none") == 0);
  const bool ipcFlag = argIndex(argv, "+ipc") >= 0;
  g_ipcAsked = argIndex(argv, "+noipc") < 0 && !modeOff &&
               (ipcFlag || modeArg != nullptr);
  g_ipcByMode = !ipcFlag;
  // create_partition_map reads +replicas only without +partitions
  int parts = 0;
  if (!peekIntArg(argv, "+partitions", &parts))
    g_partitionsByReplicas = peekIntArg(argv, "+replicas", &parts);
  g_partitionsAsked = parts > 1;
  CmiRescaleRefuseAtStartup();
}

// CmiMakeIpcManager, on entry. A backstop: ConverseInit has already refused
// a CMK_USE_SHMEM build.
void CmiRescaleRefusePool(void) {
  if (!_Cmi_rescalable) return;
  g_poolMade = true;
  CmiRescaleRefuseAtStartup();
}

void ConverseInitRescalable(int argc, char **argv, CmiStartFn fn) {
  if (CharmLibInterOperate)
    CmiAbort("ConverseInitRescalable: interoperation mode returns from "
             "ConverseInit, so it cannot rescale");
  _Cmi_rescalable = true;
  // ConverseCleanup jumps back here after a rescale. argc, argv and fn must
  // not change between the setjmp and the jump.
  switch (setjmp(g_landing)) {
  case 0:
    break;
  case 2: // this process left the job
    return;
  default:
    if (g_resumeHook != nullptr) g_resumeHook(_Cmi_rescalePass);
  }
  ConverseInit(argc, argv, fn, 0, 0);
}

void CmiSetRescaleResumeHook(CmiRescaleResumeFn fn) { g_resumeHook = fn; }

void CmiRescaleSetPointCheck(int n, const int *kinds,
                             const char *const *names,
                             CmiRescalePointCheckFn fn) {
  if (fn == nullptr) n = 0;
  if (n < 0 || n > CMI_RESCALE_POINT_MAX)
    CmiAbort("CmiRescaleSetPointCheck: %d entries\n", n);
  int longs = 0;
  for (int i = 0; i < n; i++) {
    if (kinds[i] != CMI_RESCALE_POINT_OPEN &&
        kinds[i] != CMI_RESCALE_POINT_PAIR)
      CmiAbort("CmiRescaleSetPointCheck: entry %d has kind %d\n", i, kinds[i]);
    longs += kinds[i] == CMI_RESCALE_POINT_PAIR ? 2 : 1;
  }
  if (longs > CMI_RESCALE_POINT_MAX)
    CmiAbort("CmiRescaleSetPointCheck: the entries need %d longs; at most %d\n",
             longs, CMI_RESCALE_POINT_MAX);
  for (int i = 0; i < n; i++) {
    g_pointEntries[i].kind = kinds[i];
    snprintf(g_pointEntries[i].name, sizeof(g_pointEntries[i].name), "%s",
             names[i]);
  }
  g_pointEntryCount = n;
  g_pointCheck = fn;
}

int CmiRescalePass(void) { return _Cmi_rescalePass; }

const char *CmiRescaleMembershipRefusal(void) {
  const char *why = CmiRescaleRefusal();
  if (why != nullptr) return why;
  if (CmiNumNodes() == 1 && !_Cmi_rescaleKeepNetwork)
    return "a run of one process has no process to remove, and takes in others "
           "only with +coordinator";
  if (!comm_backend::canReconfigure())
    return "the communication backend cannot change the set of processes: run "
           "with LCI over libfabric (LCI_ATTR_BACKEND=ofi), in a build with the "
           "LCI that RECONVERSE_SHRINK_EXPAND fetches";
  return nullptr;
}

const char *CmiRescaleJoinRefusal(void) {
  const char *why = CmiRescaleMembershipRefusal();
  if (why != nullptr) return why;
  if (g_coordinator.empty())
    return "the job was started without +coordinator <host>:<port>, so no "
           "process can join it";
  if (CmiRescaleLateHandlerCount() != 0)
    return "a Converse handler was registered after the start function, or on a "
           "later pass only; a process that joins does not have it and would "
           "give other handlers its number: register every handler in the start "
           "function, on every pass";
  return nullptr;
}

int CmiRescaleNewNode(int oldNode) {
  if (g_newNodeOf.empty()) return oldNode;
  if (oldNode < 0 || oldNode >= (int)g_newNodeOf.size()) return -1;
  return g_newNodeOf[oldNode];
}

int CmiRescaleMembershipChanged(void) { return _Cmi_rescaleMembershipChanged; }

int CmiRescaleKeptNodes(void) {
  return _Cmi_rescaleMembershipChanged ? g_keptNodes : CmiNumNodes();
}

int CmiRescaleFirstPass(void) { return g_firstPass; }

int CmiRescaleJoining(void) {
  return g_newcomer && _Cmi_rescalePass == 0;
}

int CmiRescaleWaiting(void) { return rescale_join::poll(); }

void CmiRescaleRequest(const char *availVector, int numOldNodes,
                       int targetNumNodes) {
  if (numOldNodes != CmiNumNodes())
    CmiAbort("CmiRescaleRequest: numOldNodes is %d, but the job has %d "
             "processes\n",
             numOldNodes, CmiNumNodes());
  int kept = numOldNodes;
  if (availVector != nullptr)
    kept -= (int)std::count(availVector, availVector + numOldNodes, 0);
  if (targetNumNodes < kept)
    CmiAbort("CmiRescaleRequest: %d of %d processes stay, but the target is "
             "%d\n",
             kept, numOldNodes, targetNumNodes);
  g_survivors.clear();
  g_joining = targetNumNodes - kept;
  if (targetNumNodes != numOldNodes || kept != numOldNodes) {
    if (availVector != nullptr && !availVector[0])
      CmiAbort("CmiRescaleRequest: process 0 must stay\n");
    const char *why = g_joining > 0 ? CmiRescaleJoinRefusal()
                                    : CmiRescaleMembershipRefusal();
    if (why != nullptr) CmiAbort("CmiRescaleRequest: %s\n", why);
    // Those that stay keep their order.
    for (int i = 0; i < numOldNodes; i++)
      if (availVector == nullptr || availVector[i]) g_survivors.push_back(i);
  }
  g_postponeWarned = false;
}

// ConverseCleanup does nothing unless the pending flag is set.
void CmiSetRescalePending(int pending) {
  if (pending) {
    const char *why = CmiRescaleRefusal();
    if (why != nullptr)
      CmiAbort("CmiSetRescalePending: this run cannot rescale: %s\n", why);
    if (_Cmi_exitStarted.load(std::memory_order_relaxed))
      CmiAbort("CmiSetRescalePending: exit has started on this process; a "
               "rescale must not be armed after the exit (see "
               "ConverseCleanup in converse.h)\n");
  }
  g_pending = pending != 0;
}

int CmiRescalePending(void) { return g_pending; }

// ConverseExit's part of the rescale point's allreduce: votes 0 for "at the
// rescale point". Skipped on a backend without allreduce, which refuses the
// rescale point. See doc/internals/rescale.md, "Exit against the rescale
// point".
void CmiRescaleExitVote(void) {
  if (!comm_backend::canAllreduce()) return;
  long v[kVoteTotal] = {0};
  comm_backend::allreduceSumLong(v, kVoteTotal);
  if (v[kAtPoint] != 0)
    CmiAbort("ConverseExit: %ld of %d processes reached the rescale point "
             "while the others exited. One PE must sequence exit and rescale: "
             "no arm after the exit started, and no exit until the survivor "
             "pass has run.\n",
             v[kAtPoint], CmiNumNodes());
}

// The network addresses of the processes that join, on every process: process
// 0 has them, and the allreduce adds zeros from the others.
static std::vector<std::vector<char>> newcomerAddresses() {
  std::vector<std::vector<char>> r;
  if (g_joining == 0) return r;
  const size_t bytes = comm_backend::networkAddress().size();
  const size_t longs = (bytes + sizeof(long) - 1) / sizeof(long);
  std::vector<long> all(longs * g_joining, 0);
  if (CmiMyNode() == 0)
    for (int i = 0; i < g_joining; i++) {
      const std::vector<char> a = rescale_join::address(i);
      memcpy(&all[i * longs], a.data(), std::min(bytes, a.size()));
    }
  comm_backend::allreduceSumLong(all.data(), (int)all.size());
  for (int i = 0; i < g_joining; i++) {
    const char *p = (const char *)&all[i * longs];
    r.emplace_back(p, p + bytes);
  }
  return r;
}

// Process 0, when no message of the old set of processes is left: lets the
// processes that join into the job. table has the addresses of all.
static void admitNewcomers(const std::vector<char> &table) {
  rescale_join::commit(g_keptNodes + g_joining, table, g_joining);
}

// The first collective of the old and the new processes: process 0 gives the
// new ones the state that every process has. node is the caller's new number.
static void shareState(int node) {
  enum { kPass, kKept, kCounters, kStateLen = kCounters + 3 };
  long v[kStateLen] = {0};
  if (node == 0) {
    long open[2];
    v[kPass] = _Cmi_rescalePass;
    v[kKept] = g_keptNodes;
    CmiReductionsPointState(&open[0], &open[1], &v[kCounters],
                            &v[kCounters + 1], &v[kCounters + 2]);
  }
  comm_backend::allreduceSumLong(v, kStateLen);
  if (!CmiRescaleJoining()) return;
  CmiReductionsSetPointState(v[kCounters], v[kCounters + 1], v[kCounters + 2]);
  g_firstPass = _Cmi_rescalePass = (int)v[kPass];
  g_keptNodes = (int)v[kKept];
}

// Removes from argv the options that a process that joins does not share with
// the job, its size and its CPUs, and returns them.
static std::vector<std::string> takeOwnOptions(char **argv) {
  std::vector<std::string> own;
  int n = 0;
  char *map = nullptr;
  for (const char *size : {"+pe", "+p", "+ppn"})
    while (CmiGetArgInt(argv, size, &n))
      own.insert(own.end(), {size, std::to_string(n)});
  while (CmiGetArgString(argv, "+pemap", &map))
    own.insert(own.end(), {"+pemap", map});
  return own;
}

// The arguments after the program's name, each with a null character at its end
static std::string packArguments(char **argv) {
  std::string all;
  for (int i = 1; argv[i] != nullptr; i++) all.append(argv[i]).push_back('\0');
  return all;
}

// A process that joins: waits until the job has registered, and returns the
// job's arguments with this process's own size and CPUs, or null if it cannot join.
static char **jobArgv(char **argv) {
  std::string arguments, why;
  if (!rescale_join::jobArguments(g_coordinator, &arguments, &why)) {
    CmiPrintf("Reconverse> +newcomer: this process did not join: %s\n",
              why.c_str());
    return nullptr;
  }
  std::vector<char *> job = {argv[0]};
  for (size_t i = 0; i < arguments.size(); i += strlen(&arguments[i]) + 1)
    job.push_back(&arguments[i]);
  job.push_back(nullptr);
  takeOwnOptions(job.data());
  const std::vector<std::string> own = takeOwnOptions(argv);
  if (packArguments(argv) != packArguments(job.data())) {
    std::string text;
    for (int i = 1; job[i] != nullptr; i++) text.append(" ").append(job[i]);
    CmiPrintf("Reconverse> +newcomer: this process was started with other "
              "arguments than the job, and uses the job's:%s\n", text.c_str());
  }
  job.resize(CmiGetArgc(job.data()));
  for (const std::string &o : own) job.push_back(const_cast<char *>(o.c_str()));
  job.push_back(nullptr);
  char **mine = CmiCopyArgs(job.data());
  for (int i = 0; mine[i] != nullptr; i++) mine[i] = strdup(mine[i]);
  return mine;
}

// First in ConverseInit: reads the options of processes that join, and returns
// the arguments that this process runs with.
char **CmiRescaleJoinOptions(char **argv) {
  if (!_Cmi_rescalable) return argv;
  char *where = nullptr;
  if (CmiGetArgStringDesc(argv, "+coordinator", &where,
                          "host:port of the job's charm_coordinator, so that "
                          "the job can take in processes started later"))
    g_coordinator = where;
  g_newcomer = CmiGetArgFlagDesc(
      argv, "+newcomer", "join the running job of the +coordinator given");
  if (g_newcomer && g_coordinator.empty())
    CmiAbort("+newcomer needs +coordinator host:port\n");
  _Cmi_rescaleKeepNetwork = !g_coordinator.empty();
  if (!g_newcomer) {
    if (!g_coordinator.empty()) g_arguments = packArguments(argv);
    return argv;
  }
  argv = jobArgv(argv);
  if (argv == nullptr) longjmp(g_landing, 2);
  // it is process 0 of its own job until it joins
  quietMode = 1;
  return argv;
}

void CmiRescaleSetIdentity(const char *text) { g_identity = text; }

static std::string hex(const void *bytes, size_t n) {
  std::string s;
  char two[3];
  for (size_t i = 0; i < n; i++) {
    snprintf(two, sizeof(two), "%02x", ((const unsigned char *)bytes)[i]);
    s += two;
  }
  return s;
}

// The ids that the linker gave the program and, if it is another file, the
// library with this function. "none" for a file linked without an id.
#if defined(__APPLE__)
static std::string buildId() {
  Dl_info self = {};
  dladdr((void *)&buildId, &self);
  std::string ids;
  for (uint32_t i = 0; i < _dyld_image_count(); i++) {
    const auto *h = (const mach_header_64 *)_dyld_get_image_header(i);
    if (h->filetype != MH_EXECUTE && (const void *)h != self.dli_fbase) continue;
    std::string id = " none";
    const char *p = (const char *)(h + 1);
    for (uint32_t c = 0; c < h->ncmds; c++, p += ((const load_command *)p)->cmdsize)
      if (((const load_command *)p)->cmd == LC_UUID)
        id = " " + hex(((const uuid_command *)p)->uuid, 16);
    ids += id;
  }
  return ids;
}
#elif defined(__linux__)
static std::string buildId() {
  struct Found {
    std::string ids;
    bool first = true; // the program comes first
  } found;
  dl_iterate_phdr([](dl_phdr_info *file, size_t, void *arg) {
    Found &f = *(Found *)arg;
    bool wanted = f.first;
    f.first = false;
    for (int i = 0; i < file->dlpi_phnum; i++) {
      const ElfW(Phdr) &h = file->dlpi_phdr[i];
      const size_t at = (size_t)&buildId - file->dlpi_addr - h.p_vaddr;
      if (h.p_type == PT_LOAD && at < h.p_memsz) wanted = true;
    }
    if (!wanted) return 0;
    std::string id = " none";
    for (int i = 0; i < file->dlpi_phnum; i++) {
      const ElfW(Phdr) &h = file->dlpi_phdr[i];
      const char *p = (const char *)(file->dlpi_addr + h.p_vaddr);
      const char *end = p + h.p_memsz;
      const size_t align = h.p_align == 8 ? 8 : 4;
      while (h.p_type == PT_NOTE && p + sizeof(ElfW(Nhdr)) <= end) {
        const auto *n = (const ElfW(Nhdr) *)p;
        const size_t desc = CMIALIGN(sizeof(*n) + n->n_namesz, align);
        if (n->n_type == NT_GNU_BUILD_ID && n->n_namesz == 4 &&
            memcmp(n + 1, "GNU", 4) == 0)
          id = " " + hex(p + desc, n->n_descsz);
        p += CMIALIGN(desc + n->n_descsz, align);
      }
    }
    f.ids += id;
    return 0;
  }, &found);
  return found.ids;
}
#else
static std::string buildId() { return " none"; }
#endif

// What a process that joins must have in common with the job, one item a line.
static std::string identity(int handlers) {
  return std::to_string(handlers) +
         " Converse handlers at its start (register none in a mainchare)\n" +
         "network provider " + comm_backend::networkProvider() +
         " (LCI_ATTR_OFI_PROVIDER_NAME, FI_PROVIDER)\n" +
         "network addresses of " +
         std::to_string(comm_backend::networkAddress().size()) +
         " bytes (network and number of devices)\n" +
         "eager messages of up to " +
         std::to_string(comm_backend::getMaxEagerBytes()) +
         " bytes (LCI_ATTR_PACKET_SIZE)\n" +
         g_identity + "build id" + buildId() + "\n";
}

// A process that joins, when its start function has returned: it is a job of
// one process. It waits until the coordinator admits it, runs what its own queues hold, and
// enters the survivor pass with the others.
static void joinJob() {
  const char *refusal = CmiRescaleMembershipRefusal();
  if (refusal != nullptr) CmiAbort("+newcomer: %s\n", refusal);
  if (CmiNumNodes() != 1)
    CmiAbort("+newcomer: start each process that joins on its own (this one "
             "is of %d)\n", CmiNumNodes());
  std::vector<char> table;
  int node = -1, numNodes = 0, got = -1;
  // a handler that runs here can register others, which the job does not have
  while (CmiRescaleNonemptyQueues() != 0) CsdSchedulePoll();
  const auto countHandlers = [] {
    return CmiRescaleStartupHandlerCount() + CmiRescaleLateHandlerCount();
  };
  const int handlers = countHandlers();
  std::string refused = rescale_join::whyRefused(identity(handlers));
  if (refused.empty() &&
      rescale_join::registerNewcomer(comm_backend::networkAddress())) {
    while ((got = rescale_join::pollAdmitted(&node, &numNodes, &table)) == 0) {
      CsdSchedulePoll();
      usleep(1000);
      if (countHandlers() != handlers) {
        refused = "a Converse handler was registered while it waited; the job "
                  "does not have it";
        got = -1;
        break;
      }
    }
  }
  quietMode = quietModeRequested;
  if (got < 0) {
    CmiError("Reconverse> +newcomer: this process did not join: %s\n",
             refused.empty() ? "the job has ended, or the coordinator has gone"
                             : refused.c_str());
    CmiRescaleLeave();
    if (!refused.empty()) exit(EXIT_FAILURE);
    longjmp(g_landing, 2);
  }
  while (CmiRescaleNonemptyQueues() != 0) CsdSchedulePoll();
  if (countHandlers() != handlers) // one that ran after the admission
    CmiAbort("+newcomer: a Converse handler was registered while this process "
             "waited to join; the job does not have it\n");
  comm_backend::join(table, numNodes, node);
  shareState(node);
  _Cmi_rescaleMembershipChanged = true;
  g_newNodeOf.assign(1, -1); // it had no number before
  CmiRescaleSetNodes(node, numNodes);
  longjmp(g_landing, 1);
}

// The first pass's start function has returned on this process.
void CmiRescaleStarted(void) {
  if (CmiRescaleJoining()) joinJob();
  if (g_coordinator.empty()) return;
  const char *why = CmiRescaleMembershipRefusal();
  if (why != nullptr) CmiAbort("+coordinator: %s\n", why);
  if (CmiMyNode() == 0)
    rescale_join::registerJob(g_coordinator,
                              identity(CmiRescaleStartupHandlerCount()),
                              comm_backend::networkAddress(), g_arguments);
}

int ConverseCleanup(void) {
  if (!g_pending) return 0;
  if (_Cmi_exitStarted.load(std::memory_order_relaxed))
    CmiAbort("ConverseCleanup: exit has started on this process while a "
             "rescale is pending. One PE must sequence exit and rescale.\n");
  if (!CthIsMainThread(CthSelf()))
    CmiAbort("ConverseCleanup: the rescale point must be reached on the PE's "
             "main thread, from a handler the scheduler runs, not inside a "
             "user-level thread\n");
  if (CcdCallbackDepth() != 0)
    CmiAbort("ConverseCleanup: the rescale point must not be reached inside a "
             "Ccd callback (CcdCallOnCondition, CcdCallFnAfter or a periodic "
             "one); call it from a handler. A callback can send its PE a "
             "message whose handler calls ConverseCleanup.\n");
  if (!_Cmi_startFnReturned)
    CmiAbort("ConverseCleanup: the rescale point must not be reached before "
             "this pass's start function has returned (here from a handler "
             "that CsdSchedulePoll or CsdScheduler ran inside it); reach it "
             "from a handler the scheduler runs after the start function.\n");
  // again: a handler may have been registered since the request
  if (g_joining > 0) {
    const char *why = CmiRescaleJoinRefusal();
    if (why != nullptr) CmiAbort("ConverseCleanup: %s\n", why);
  }

  const int N = CmiNumNodes();
  const int myNode = CmiMyNode();

  // Flush rounds. Each round flushes sends, meets at a barrier and sums the
  // job's sent and arrived counts. The flush ends when the two sums are equal
  // and the same as in the previous round. See doc/internals/rescale.md,
  // "The rescale point".
  long v[kVoteTotal];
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
    v[kAtPoint] = 1;
    long pe, node, req;
    CmiReductionsPointState(&v[kOpenPe], &v[kOpenNode], &pe, &node, &req);
    v[kPeCount] = pe & kCounterMask;
    v[kPeCountSq] = v[kPeCount] * v[kPeCount];
    v[kNodeCount] = node & kCounterMask;
    v[kNodeCountSq] = v[kNodeCount] * v[kNodeCount];
    v[kReqCount] = req & kCounterMask;
    v[kReqCountSq] = v[kReqCount] * v[kReqCount];
    v[kPlan] = planHash();
    v[kPlanSq] = v[kPlan] * v[kPlan];
    v[kQueued] = g_survivors.empty() ? 0 : CmiRescaleNonemptyQueues();
    v[kGone] = 0;
    if (myNode == 0 && g_joining > 0)
      v[kGone] = std::max(0, g_joining - rescale_join::poll());
    for (int i = kVoteLen; i < kVoteTotal; i++) v[i] = 0;
    if (g_pointCheck != nullptr) g_pointCheck(&v[kVoteLen]);
    comm_backend::allreduceSumLong(v, kVoteTotal);
    if (v[kAtPoint] != N)
      CmiAbort("ConverseCleanup: %ld of %d processes reached the rescale point "
               "while the others exited. One PE must sequence exit and "
               "rescale: no arm after the exit started, and no exit until the "
               "survivor pass has run.\n",
               v[kAtPoint], N);
    if (!allEqual(v[kPlan], v[kPlanSq], N))
      CmiAbort("ConverseCleanup: the processes were given different rescale "
               "requests (CmiRescaleRequest)\n");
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

  // Postpone if a reduction slot is open, the counters differ, or the layer
  // above's check fails.
  const bool countersDiffer = !allEqual(v[kPeCount], v[kPeCountSq], N) ||
                              !allEqual(v[kNodeCount], v[kNodeCountSq], N) ||
                              !allEqual(v[kReqCount], v[kReqCountSq], N);
  char why[192] = "";
  if (v[kOpenPe] != 0 || v[kOpenNode] != 0 || countersDiffer)
    snprintf(why, sizeof(why),
             "a reduction is in progress (open slots: %ld PE, %ld node; "
             "reduction counters %s between processes)",
             v[kOpenPe], v[kOpenNode], countersDiffer ? "differ" : "agree");
  else
    pointCheckFailure(&v[kVoteLen], why, sizeof(why));
  // A queued message is lost with its process, and a broadcast that is part
  // way down its tree would continue on a tree of another size.
  if (why[0] == '\0' && v[kQueued] != 0)
    snprintf(why, sizeof(why), "%ld scheduler queues hold messages, and the "
             "set of processes is to change", v[kQueued]);
  if (why[0] == '\0' && v[kGone] != 0)
    snprintf(why, sizeof(why), "%ld of the %d processes that were to join have "
             "gone", v[kGone], g_joining);
  if (why[0] != '\0') {
    if (myNode == 0 && !g_postponeWarned) {
      g_postponeWarned = true;
      CmiPrintf("Reconverse> Warning: rescale %d postponed: %s; it will be "
                "retried at the next rescale point\n",
                _Cmi_rescalePass + 1, why);
    }
    return CMI_RESCALE_POSTPONED;
  }

  if (myNode == 0)
    CmiPrintf("Reconverse> Rescale %d: the job was quiet after %d flush "
              "rounds (%.3f ms)\n",
              _Cmi_rescalePass + 1, round + 1,
              (CmiWallTimer() - start) * 1e3);
  // Completion callbacks can send and receive at the rescale point; what
  // they counted after the last read stays for the next rescale point.
  CmiRescaleSubtractAmCounts(mySent, myArrived);

  // No process starts its survivor pass until every process has finished the
  // rescale point.
  comm_backend::barrier();

  g_pending = false;
  _Cmi_rescalePass++;
  _Cmi_rescaleMembershipChanged = !g_survivors.empty();
  g_newNodeOf.clear();
  if (_Cmi_rescaleMembershipChanged) {
    g_newNodeOf.assign(N, -1);
    g_keptNodes = (int)g_survivors.size();
    const int newN = g_keptNodes + g_joining;
    for (int i = 0; i < g_keptNodes; i++) g_newNodeOf[g_survivors[i]] = i;
    const int newNode = g_newNodeOf[myNode];
    comm_backend::reconfigure(g_survivors, newNode, newcomerAddresses(),
                              g_joining > 0 && myNode == 0 ? admitNewcomers
                                                           : nullptr);
    if (g_joining > 0 && newNode >= 0) shareState(newNode);
    g_survivors.clear();
    g_joining = 0;
    if (newNode < 0) {
      CmiRescaleLeave();
      longjmp(g_landing, 2);
    }
    CmiRescaleSetNodes(newNode, newN);
  }
  longjmp(g_landing, 1);
}

#else // !CMK_SHRINK_EXPAND

const char *CmiRescaleRefusal(void) {
  return "reconverse was built without RECONVERSE_SHRINK_EXPAND, so it cannot "
         "rescale";
}

static void notBuilt(const char *where) {
  CmiAbort("%s: %s\n", where, CmiRescaleRefusal());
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

const char *CmiRescaleMembershipRefusal(void) { return CmiRescaleRefusal(); }

const char *CmiRescaleJoinRefusal(void) { return CmiRescaleRefusal(); }

int CmiRescaleNewNode(int oldNode) { return oldNode; }

int CmiRescaleMembershipChanged(void) { return 0; }

int CmiRescaleKeptNodes(void) { return CmiNumNodes(); }

int CmiRescaleFirstPass(void) { return 0; }

int CmiRescaleJoining(void) { return 0; }
void CmiRescaleSetIdentity(const char *) {}

int CmiRescaleWaiting(void) { return 0; }

void CmiSetRescalePending(int pending) {
  if (pending) notBuilt("CmiSetRescalePending");
}

int CmiRescalePending(void) { return 0; }

int ConverseCleanup(void) { return 0; }

int CmiRescalePass(void) { return 0; }

void CmiSetRescaleResumeHook(CmiRescaleResumeFn fn) { (void)fn; }

void CmiRescaleKeepHandlers(int n) {
  (void)n;
  notBuilt("CmiRescaleKeepHandlers");
}

int CmiRescaleStartupHandlerCount(void) { return 0; }

void CmiRescaleSetPointCheck(int n, const int *kinds,
                             const char *const *names,
                             CmiRescalePointCheckFn fn) {
  (void)n;
  (void)kinds;
  (void)names;
  (void)fn;
}

#endif // CMK_SHRINK_EXPAND
