#include "comm_backend/comm_backend_internal.h"
#include "converse_internal.h"
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <mutex>

namespace comm_backend {

CommBackendBase *gCommBackend = nullptr;
int gNumNodes = 1;
int gMyNodeID = 0;

bool gInteropMpiCommSet = false;
int gInteropMpiComm = 0;

// default to LCI if both are enabled
#ifdef RECONVERSE_ENABLE_COMM_LCI2
static const char *const kDefaultBackend = "lci";
#elif defined(RECONVERSE_ENABLE_COMM_LCW)
static const char *const kDefaultBackend = "lcw";
#else
static const char *const kDefaultBackend = "none";
#endif

// The value that follows the first `flag` in argv, which is the one
// CmiGetArgStringDesc takes, or def; argv is not changed.
static const char *peekArg(char **argv, const char *flag, const char *def) {
  for (int i = 0; argv != nullptr && argv[i] != nullptr; i++)
    if (strcmp(argv[i], flag) == 0)
      return argv[i + 1] != nullptr ? argv[i + 1] : def;
  return def;
}

bool usesMpiTransport(char **argv) {
#if defined(RECONVERSE_ENABLE_COMM_LCW) && defined(RECONVERSE_LCW_MPI)
  if (strcmp(peekArg(argv, "+backend", kDefaultBackend), "lcw") != 0)
    return false;
  lcw::backend_t backend;
  return lcw_impl::resolveBackend(peekArg(argv, "+lcw_backend", nullptr),
                                  &backend) &&
         backend == lcw::backend_t::MPI;
#else
  return false;
#endif
}

// Warns, from the launcher's first process, when a launcher started several
// processes but this one runs as a job of one (doc/internals/comm-backend.md,
// "Startup"). reason says why it is a job of one.
static void warnIfLauncherStartedMore(const char *reason) {
  static const char *const kLauncherSizes[][2] = {
      {"SLURM_STEP_NUM_TASKS", "srun"},
      {"OMPI_COMM_WORLD_SIZE", "mpirun"},
      {"PMI_SIZE", "the launcher"}};
  for (const auto &v : kLauncherSizes) {
    const char *n = getenv(v[0]);
    if (n == nullptr || atoi(n) <= 1) continue;
    const char *rank = getenv("SLURM_PROCID");
    if (rank == nullptr) rank = getenv("OMPI_COMM_WORLD_RANK");
    if (rank == nullptr) rank = getenv("PMI_RANK");
    if (rank != nullptr && atoi(rank) != 0) return;
    fprintf(stderr,
            "Reconverse> Warning: %s started %s processes (%s=%s), but this "
            "one runs as a job of one process (%s), so they run as %s "
            "separate copies of the program.\n",
            v[1], n, v[0], n, reason, n);
    return;
  }
}

void init(char **argv) {
  const char *backend_str = kDefaultBackend;
  if (gInteropMpiCommSet && !usesMpiTransport(argv))
    CmiAbort("CmiInteropSetMpiComm was called, but this run's communication "
             "backend is not LCW over MPI (+backend lcw, without +lcw_backend "
             "or with +lcw_backend mpi, in a build whose LCW has the MPI "
             "backend).\n");
  char *backend_str_input = nullptr;
  CmiGetArgStringDesc(argv, "+backend", &backend_str_input,
                      "Communication backend to use {lci, lcw} ");
  if (backend_str_input) {
    backend_str = backend_str_input;
  }
#ifdef RECONVERSE_ENABLE_COMM_LCI2
  // Whichever backend runs, and however many processes there are.
  lci_impl::parseArgs(argv);
#endif
  if (strcmp(backend_str, "lci") == 0) {
#ifdef RECONVERSE_ENABLE_COMM_LCI2
    // A job of one process does not start LCI, unless others may join it.
    if (lci_impl::bootstrapNumProcesses() == 1 && !_Cmi_rescaleKeepNetwork) {
      lci_impl::closeBootstrap();
      warnIfLauncherStartedMore(
          "no PMI service reached it; with srun, use srun --mpi=pmi2");
      return;
    }
    if (!lci_impl::prepareLockedMemory()) {
      lci_impl::closeBootstrap();
      CmiStartupExit();
    }
    gCommBackend = new lci_impl::CommBackendLCI();
#else
    CmiAbort("LCI backend is not enabled in this build.\n");
#endif
  } else if (strcmp(backend_str, "lcw") == 0) {
#ifdef RECONVERSE_ENABLE_COMM_LCW
    gCommBackend = new lcw_impl::CommBackendLCW();
#else
    CmiAbort("LCW backend is not enabled in this build.\n");
#endif
  } else if (strcmp(backend_str, "none") == 0) {
    warnIfLauncherStartedMore(backend_str_input != nullptr
                                  ? "+backend none"
                                  : "this build has no network backend");
    return;
  } else {
    CmiAbort("Unknown communication backend: %s\n", backend_str);
  }

  gCommBackend->init(argv);
  gMyNodeID = gCommBackend->getMyNodeId();
  gNumNodes = gCommBackend->getNumNodes();
  if (gNumNodes == 1 && !_Cmi_rescaleKeepNetwork) {
    //DEBUGF("Only one node detected, exiting comm backend\n");
    exit();
  }
}

void init_mempool() {
  if (gCommBackend == nullptr) {
    return;
  }
  gCommBackend->init_mempool();
}

void exit() {
  if (gCommBackend) {
    gCommBackend->exit();
    delete gCommBackend;
    gCommBackend = nullptr;
  }
}

// Ends the process as CmiAbort does when the backend's abort returns.
static void abortAtExit() {
  std::signal(SIGABRT, SIG_DFL);
  abort();
}

void abortAll(int exit_code, const char *msg) {
  if (gCommBackend) {
    // A PMI abort can end this process with exit() (PMI2_Abort does), whose
    // static destructors would unmap the IPC pool while other PE threads
    // poll it. A handler registered now runs before those destructors.
    static std::once_flag registered;
    std::call_once(registered, [] { std::atexit(abortAtExit); });
    gCommBackend->abortAll(exit_code, msg);
  }
}

void checkThreads(int num_threads) {
  if (gCommBackend) {
    gCommBackend->checkThreads(num_threads);
  }
}

void initThread(int thread_id, int num_threads) {
  if (gCommBackend == nullptr) {
    return;
  }
  gCommBackend->initThread(thread_id, num_threads);
}

void exitThread() {
  if (gCommBackend == nullptr) {
    return;
  }
  gCommBackend->exitThread();
}

int getMyNodeId() { return gMyNodeID; }

int getNumNodes() { return gNumNodes; }

bool isRMACapable() {
  if (gCommBackend == nullptr) {
    return false;
  }
  return gCommBackend->isRMACapable();
}

AmHandler registerAmHandler(CompHandler handler) {
  if (gCommBackend == nullptr) {
    return -1;
  }
  return gCommBackend->registerAmHandler(handler);
}

void issueAm(int rank, const void *msg, size_t size, mr_t mr, CompHandler localComp,
             AmHandler remoteComp, void *user_context) {
  if (gCommBackend == nullptr) {
    return;
  }
  gCommBackend->issueAm(rank, msg, size, mr, localComp, remoteComp, user_context);
}

void issueRget(int rank, const void *local_buf, size_t size, mr_t local_mr,
               void* remote_buf, void *rmr, CompHandler localComp, void *user_context) {
  if (gCommBackend == nullptr) {
    return;
  }
  gCommBackend->issueRget(rank, local_buf, size, local_mr, remote_buf, rmr,
                          localComp, user_context);
}

void issueRput(int rank, const void *local_buf, size_t size, mr_t local_mr,
               uintptr_t remote_disp, void *rmr, CompHandler localComp, void *user_context) {
  if (gCommBackend == nullptr) {
    return;
  }
  gCommBackend->issueRput(rank, local_buf, size, local_mr, remote_disp, rmr,
                          localComp, user_context);
}

bool isPutSignalCapable() {
  return gCommBackend != nullptr && gCommBackend->isPutSignalCapable();
}

bool isPutSignalNative() {
  return isPutSignalCapable() && gCommBackend->isPutSignalNative();
}

size_t getMaxEagerBytes() {
  return gCommBackend == nullptr ? 0 : gCommBackend->getMaxEagerBytes();
}

int registerPutSignalKind(PutSignalHandler handler, void *ctx, int nranks) {
  if (!isPutSignalCapable()) {
    return -1;
  }
  return gCommBackend->registerPutSignalKind(handler, ctx, nranks);
}

void issueRputSignal(int rank, const void *local_buf, size_t size,
                     mr_t local_mr, uintptr_t remote_disp, void *rmr,
                     int dest_rank, int kind, uint16_t signal,
                     CompHandler localComp, void *user_context) {
  if (gCommBackend == nullptr) {
    return;
  }
  gCommBackend->issueRputSignal(rank, local_buf, size, local_mr, remote_disp,
                                rmr, dest_rank, kind, signal, localComp,
                                user_context);
}

// Without a backend allocator: std::malloc with room to align the data to
// CMI_ALLOC_ALIGN, and the malloc'd address stored just before the
// CmiChunkHeader (doc/internals/comm-backend.md, "Message memory layout").
// malloc returns kMallocAlign-aligned memory, so the data is at most
// kFallbackPad bytes past it: kFallbackFront rounded up to kMallocAlign
// leaves at most CMI_ALLOC_ALIGN - kMallocAlign to the next boundary.
static constexpr size_t kFallbackFront = sizeof(void *) + sizeof(CmiChunkHeader);
static constexpr size_t kMallocAlign = alignof(std::max_align_t);
static_assert(CMI_ALLOC_ALIGN % kMallocAlign == 0,
              "malloc's alignment must divide CMI_ALLOC_ALIGN");
static constexpr size_t kFallbackPad =
    CMIALIGN(kFallbackFront, kMallocAlign) + CMI_ALLOC_ALIGN - kMallocAlign;

static void **fallbackBaseSlot(void *msg) {
  return reinterpret_cast<void **>(static_cast<char *>(msg) - kFallbackFront);
}

void *malloc(int nbytes)
{
  if (gCommBackend) {
    if (void *p = gCommBackend->malloc(nbytes)) {
      return p;
    }
  }
  void *base = std::malloc(kFallbackPad + (size_t)nbytes);
  if (base == nullptr)
    CmiAbort("CmiAlloc: out of memory allocating %d bytes\n", nbytes);
  void *msg = (void *)CMIALIGN((uintptr_t)base + kFallbackFront, CMI_ALLOC_ALIGN);
  *fallbackBaseSlot(msg) = base;
  // Mark fallback allocations so comm_backend::free can dispatch correctly.
  MRFIELD(msg) = MR_NULL;
  return msg;
}

void free(void *msg)
{
  if (msg == nullptr) {
    return;
  }
  if (gCommBackend == nullptr || MRFIELD(msg) == MR_NULL) {
    void *base = *fallbackBaseSlot(msg);
    CmiAssert((size_t)((char *)msg - (char *)base) >= kFallbackFront &&
              (size_t)((char *)msg - (char *)base) < kFallbackFront + CMI_ALLOC_ALIGN);
    std::free(base);
    return;
  }
  gCommBackend->free(msg);
}

bool progress(void) {
  if (gCommBackend == nullptr) {
    return false;
  }
  return gCommBackend->progress();
}

bool threadMustPoll(void) {
  if (gCommBackend == nullptr) {
    return false;
  }
  return gCommBackend->threadMustPoll();
}

void flushSends(bool mayGiveUp) {
  if (gCommBackend == nullptr) {
    return;
  }
  gCommBackend->flushSends(mayGiveUp);
}

void barrier(void) {
  if (gCommBackend == nullptr) {
    return;
  }
  gCommBackend->barrier();
}

bool canAllreduce(void) {
  return gCommBackend == nullptr || gCommBackend->canAllreduce();
}

void allreduceSumLong(long *inout, int n) {
  if (gCommBackend == nullptr) {
    return;
  }
  gCommBackend->allreduceSumLong(inout, n);
}

bool canReconfigure(void) {
  return gCommBackend != nullptr && gCommBackend->canReconfigure();
}

std::vector<char> networkAddress(void) {
  return gCommBackend == nullptr ? std::vector<char>()
                                 : gCommBackend->networkAddress();
}

std::string networkProvider(void) {
  return gCommBackend == nullptr ? "" : gCommBackend->networkProvider();
}

void join(const std::vector<char> &table, int numNodes, int nodeId) {
  if (gCommBackend == nullptr) CmiAbort("join: no network backend");
  gCommBackend->join(table, numNodes, nodeId);
  gMyNodeID = gCommBackend->getMyNodeId();
  gNumNodes = gCommBackend->getNumNodes();
}

void reconfigure(const std::vector<int> &survivors, int newNodeId,
                 const std::vector<std::vector<char>> &newcomers,
                 QuietFn quiet) {
  if (gCommBackend == nullptr)
    CmiAbort("reconfigure: this run has one process and no network backend");
  gCommBackend->reconfigure(survivors, newNodeId, newcomers, quiet);
  if (newNodeId >= 0) {
    gMyNodeID = gCommBackend->getMyNodeId();
    gNumNodes = gCommBackend->getNumNodes();
  }
}

mr_t registerMemory(void *addr, size_t size) {
  if (gCommBackend == nullptr) {
    return nullptr;
  }
  return gCommBackend->registerMemory(addr, size);
}

size_t getRMR(mr_t mr, const void *base, void *addr, size_t size) {
  if (gCommBackend == nullptr) {
    return 0;
  }
  return gCommBackend->getRMR(mr, base, addr, size);
}

bool ensureRegisteredFor(mr_t mr, const void *rkey, char *why,
                         size_t whyBytes) {
  if (gCommBackend == nullptr) {
    return true;
  }
  return gCommBackend->ensureRegisteredFor(mr, rkey, why, whyBytes);
}

bool tryGetRMR(mr_t mr, const void *base, void *addr, size_t size, char *why,
               size_t whyBytes) {
  if (gCommBackend == nullptr) {
    return true;
  }
  return gCommBackend->tryGetRMR(mr, base, addr, size, why, whyBytes);
}

std::atomic<RegistrationRefuser> g_testRefuser{nullptr};

void setTestRegistrationRefuser(RegistrationRefuser refuses) {
  g_testRefuser.store(refuses, std::memory_order_release);
}

void deregisterMemory(mr_t mr) {
  if (gCommBackend == nullptr) {
    return;
  }
  gCommBackend->deregisterMemory(mr);
}

} // namespace comm_backend

int CmiInteropMpiTransport(char **argv) {
  return comm_backend::usesMpiTransport(argv);
}

void CmiInteropSetMpiComm(int fcomm) {
  comm_backend::gInteropMpiComm = fcomm;
  comm_backend::gInteropMpiCommSet = true;
}
