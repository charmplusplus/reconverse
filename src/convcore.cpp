//+pe <N> threads, each running a scheduler
#include "barrier.h"
#include "converse_internal.h"
#include "conv-ccs.h"
#include "queue.h"
#include "taskqueue.h"
#include "scheduler.h"
#include "cldb.h"

#include <cerrno>
#include <chrono>
#include <cinttypes>
#include <conv-rdma.h>
#include <csignal>
#include <cstdarg>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <stdio.h>
#include <string>
#include <sys/stat.h>
#ifdef RECONVERSE_USE_JEMALLOC
#include <dlfcn.h>
#endif
#include <stdlib.h>
#include <thread>
#include <vector>
#if defined(__GLIBC__)
#include <malloc.h>
#endif
#ifdef _WIN32
#include "win32_compat.h"
#else
#include "rescale/join.h"
#include <pthread.h>
#include <sys/time.h>
#include <unistd.h>
#endif
#ifdef __APPLE__
#include <sys/sysctl.h>
#endif
#ifdef __linux__
#include <sched.h>
#endif

// GLOBALS
#if CMI_MSG_FREE_CHECKS
static void CmiFreedRingDrain();
static void CmiFreedRingInitArgs(char **argv);
#endif

static char **Cmi_argv;
char **Cmi_argvcopy; // do not remove, needed for tracing
int Cmi_npes;        // total number of PE's across the entire system
int Cmi_nranks; // TODO: this isnt used in old converse, but we need to know how
                // many PEs are on our node?
int Cmi_mynode;
int Cmi_mynodesize; // represents the number of PE's/threads on a single
                    // physical node. In SMP mode, each PE is run by a seperate
                    // thread, so Cmi_nodesize in that case represents the
                    // number of threads (PEs) on that machine
int Cmi_numnodes;   // represents the number of physical nodes/systems machine
int Cmi_nodestart;
std::vector<CmiHandlerInfo> **CmiHandlerTable; // array of handler vectors
std::atomic<int> numPEsReadyForExit {0};
ConverseNodeQueue<void *> *CmiNodeQueue;
CpvDeclare(Queue, CsdSchedQueue);
CpvDeclare(TaskQueue, CsdTaskQueue);
CsvDeclare(Queue, CsdNodeQueue);
CsvDeclare(CsdNodeQueueLen_t, CsdNodeQueueLen);
static_assert(sizeof(CsdNodeQueueLen_t) == CMI_CACHE_LINE_SIZE &&
                  alignof(CsdNodeQueueLen_t) == CMI_CACHE_LINE_SIZE,
              "CsdNodeQueueLen must own exactly one cache line");

// Data padded to keep PEs from sharing a cache line (CsdNodeQueueLen, the LCI
// per-device locks) is padded to the compile-time CMI_CACHE_LINE_SIZE. Warn if
// this machine's line is larger, so the padding no longer separates them. The
// OS may not report a size (sysconf returns 0 or -1 on some systems); then
// there is nothing to check.
static void CmiCheckCacheLineSize() {
  long line = 0;
#if defined(__APPLE__)
  int64_t value = 0;
  size_t len = sizeof(value);
  if (sysctlbyname("hw.cachelinesize", &value, &len, NULL, 0) == 0)
    line = (long)value;
#elif defined(_WIN32)
  DWORD bytes = 0;
  GetLogicalProcessorInformation(NULL, &bytes);
  std::vector<SYSTEM_LOGICAL_PROCESSOR_INFORMATION> info(
      bytes / sizeof(SYSTEM_LOGICAL_PROCESSOR_INFORMATION));
  if (!info.empty() && GetLogicalProcessorInformation(info.data(), &bytes)) {
    for (const auto &i : info)
      if (i.Relationship == RelationCache && i.Cache.Level == 1 &&
          i.Cache.Type != CacheInstruction) {
        line = (long)i.Cache.LineSize;
        break;
      }
  }
#elif defined(_SC_LEVEL1_DCACHE_LINESIZE)
  line = sysconf(_SC_LEVEL1_DCACHE_LINESIZE);
#endif
  if (line > CMI_CACHE_LINE_SIZE)
    printf("Reconverse> Warning: this machine's cache line is %ld bytes, but "
           "reconverse was built to pad shared data to %d bytes "
           "(CMI_CACHE_LINE_SIZE in converse.h); PEs may still contend on "
           "shared lines. Rebuild with a larger CMI_CACHE_LINE_SIZE.\n",
           line, CMI_CACHE_LINE_SIZE);
}

// Opening the network can bind the thread that opens it to one CPU. psm2
// (Omni-Path) does: unless HFI_NO_CPUAFFINITY is set, psm2_ep_open binds the
// calling thread to the CPU the hfi1 driver picks for its receive context
// (CPU 0 or 2 on Stampede3's SKX nodes, for a process whose mask is the whole
// node), and closing the endpoint does not undo it. The PE threads are created
// afterwards by this same thread, and a new thread starts with its creator's
// mask, so every PE of the process ran on that one CPU (reconverse#320).
// ConverseInit saves the main thread's mask before comm_backend::init and puts
// it back afterwards. Binding by +pemap or +setcpuaffinity happens later, on
// each PE, and is unaffected.
#if defined(__linux__) && defined(CPU_SETSIZE)
static cpu_set_t initThreadMask;
static bool initThreadMaskSaved = false;

static void CmiSaveInitThreadMask() {
  initThreadMaskSaved =
      sched_getaffinity(0, sizeof(initThreadMask), &initThreadMask) == 0;
}

static void CmiRestoreInitThreadMask() {
  cpu_set_t now;
  if (!initThreadMaskSaved ||
      sched_getaffinity(0, sizeof(now), &now) != 0 ||
      CPU_EQUAL(&now, &initThreadMask))
    return;
  if (sched_setaffinity(0, sizeof(initThreadMask), &initThreadMask) != 0)
    fprintf(stderr,
            "Reconverse> WARNING: the network layer changed the main "
            "thread's CPU mask and restoring it failed (%s); PE threads "
            "will start with the changed mask\n",
            strerror(errno));
}
#else
static void CmiSaveInitThreadMask() {}
static void CmiRestoreInitThreadMask() {}
#endif

CsvDeclare(CmiNodeLock, CsdNodeQueueLock);
// CmiWallTimer's clock: std::chrono::steady_clock, as in classic Converse
// (hrctimer.C).
using CmiClock = std::chrono::steady_clock;
static CmiClock::time_point Cmi_startPoint;
// The system clock at Cmi_startPoint, in seconds since 1970.
static double Cmi_startSystemTime;
CmiSpanningTreeInfo *_topoTree = NULL;
int CharmLibInterOperate;
int CmiInteropReturnOnExit;
int _immediateLock = 0;
std::atomic<int> _cleanUp = 0;
void *memory_stack_top;
CmiNodeLock _smp_mutex;
CpvDeclare(std::vector<NcpyOperationInfo *>, newZCPupGets);
CpvCExtern(int, interopExitFlag);
CpvDeclare(int, interopExitFlag);
std::atomic<int> ckExitComplete{0};
int quietMode;
int quietModeRequested;
int userDrivenMode;
int _replaySystem = 0;
// No-op, as in classic Converse's default allocator (memory.C): only the
// charmdebug allocator implements it. Charm's record-replay (+record/+replay,
// ck.C CkMessageWatcherInit) calls it unconditionally when CMK_REPLAYSYSTEM
// is enabled, so the symbol must exist for replay-capable builds.
void CpdSetInitializeMemory(int v) { }
static int CmiMemoryIs_flag=0;
CsvDeclare(CmiIpcManager*, coreIpcManager_);
int Cmi_usched;
int Cmi_initret;

CmiNodeLock CmiMemLock_lock;
// C linkage, like interopExitFlag above: CkLoop.h declares it CpvCExtern. GCC
// does not decorate variable names, so only MSVC notices a mismatch.
CpvCExtern(int, isHelperOn);
CpvDeclare(int, isHelperOn);
//partition
PartitionInfo _partitionInfo;
int _Cmi_mype_global;
int _Cmi_numpes_global;
int _Cmi_mynode_global;
int _Cmi_numnodes_global;
int Cmi_nodestartGlobal;
int backend_poll_freq;
int thread_queue_max; // +thread_queue_max: old scheduler, consecutive thread-queue messages before the priority queue gets a turn
bool thread_queue_per_producer; // +thread_queue_per_producer: PE thread queues keep one sub-queue per producer (moodycamel)
int node_queue_max; // +node_queue_max: consecutive node-queue messages before the PE's own work gets a turn (both schedulers)
int backend_poll_thread;

// See converse.h. Written only by ConverseCleanup, just before its jump.
extern "C" {
int _Cmi_rescalePass = 0;
}
bool _Cmi_rescaleKeepNetwork = false;

#if CMK_SHRINK_EXPAND
// This run may rescale. Set by ConverseInitRescalable.
bool _Cmi_rescalable = false;
#endif

void (*CmiTraceFn)(char **argv) = nullptr;
void (*CmiIsomallocInitFn)(char **argv) = nullptr;


// PE LOCALS that need global access sometimes
static ConverseQueue<void *> **Cmi_queues; // array of queue pointers
static ConverseQueue<void *> **Cmi_urgentQueues; // per-PE, polled before every other queue

#if CMK_SHRINK_EXPAND
// Handler replay on a survivor pass, per rank. See doc/internals/rescale.md,
// "Handler registration replay".
// The function each slot was registered with; null for a slot made by
// CmiNumberHandler alone.
static std::vector<void *> **Cmi_handlerRegisteredFn;
// The index the next registration gets on a survivor pass; -1 outside one.
static int *Cmi_handlerReplayNext;
// The table size when the first pass's start function returned.
static int *Cmi_handlerStartupCount;

// Per rank, in a rescalable run: a copy of the arguments made just before the
// first pass's start function, the argv the current pass gave it, and the
// handler table size at that point.
static char ***Cmi_startArgv;
static char ***Cmi_passArgv;
static int *Cmi_handlerStartBase;

// Set when this PE's start function returns, cleared at the start of a
// survivor pass. ConverseCleanup refuses the rescale point while it is clear.
thread_local bool _Cmi_startFnReturned = false;

// Exit has started on this process (CmiExitHandler or ConverseExit). Every PE
// of the process may write it.
std::atomic<bool> _Cmi_exitStarted{false};
#endif

// PE LOCALS
// -1 until CmiInitState runs, so a thread that is not a PE never matches its
// own rank in CmiSyncSendAndFreeNoPersistent and is kept off the unlocked
// CsdSchedQueue: its sends go through CmiPushPE to the destination's thread
// queue
thread_local int Cmi_myrank = -1;
thread_local CmiState Cmi_state;
thread_local bool idle_condition;
thread_local double idle_time;

// Special operation handlers (TODO: should these be special values instead like
// the exit handler)
int Cmi_exitHandler;

// TODO: padding for all these thread_locals and cmistates?

comm_backend::AmHandler g_amHandler;

CpvStaticDeclare(double, clocktick);
CpvStaticDeclare(int,inittime_wallclock);
CpvStaticDeclare(int,inittime_virtual);

void registerTraceInit(void (*fn)(char **argv)) {
  CmiTraceFn = fn;
}

void registerIsomallocInit(void (*fn)(char **argv)) {
  CmiIsomallocInitFn = fn;
}

void CommLocalHandler(comm_backend::Status status) {
  CmiFree(const_cast<void *>(status.local_buf));
}

#if CMK_SHRINK_EXPAND
// Converse messages this process handed to the backend for another process,
// and Converse messages from another process that were queued here. Counted
// only in a rescalable run; the rescale point reads them.
static std::atomic<long> Cmi_amSent{0};
static std::atomic<long> Cmi_amArrived{0};
#define CMI_COUNT_AM_SENT()                                                    \
  do {                                                                         \
    if (_Cmi_rescalable)                                                       \
      Cmi_amSent.fetch_add(1, std::memory_order_relaxed);                      \
  } while (0)

// The same counts for an active message of another handler (CmiSignal).
void CmiRescaleCountAmSent(void) { CMI_COUNT_AM_SENT(); }
void CmiRescaleCountAmArrived(void) {
  if (_Cmi_rescalable)
    Cmi_amArrived.fetch_add(1, std::memory_order_relaxed);
}

void CmiRescaleAmCounts(long *sent, long *arrived) {
  *sent = Cmi_amSent.load(std::memory_order_relaxed);
  *arrived = Cmi_amArrived.load(std::memory_order_relaxed);
}

// Subtracts the counts this process read in the rescale point's final round.
// What remains was counted after that read.
void CmiRescaleSubtractAmCounts(long sent, long arrived) {
  Cmi_amSent.fetch_sub(sent, std::memory_order_relaxed);
  Cmi_amArrived.fetch_sub(arrived, std::memory_order_relaxed);
}

int CmiRescaleNonemptyQueues(void) {
  const int r = CmiMyRank();
  return (Cmi_queues[r]->empty() ? 0 : 1) +
         (Cmi_urgentQueues[r]->empty() ? 0 : 1) +
         (CmiNodeQueue->empty() ? 0 : 1) +
         (QueueEmpty(CpvAccess(CsdSchedQueue)) ? 0 : 1) +
         (QueueEmpty(CsvAccess(CsdNodeQueue)) ? 0 : 1) +
         (CldSeedCount() == 0 ? 0 : 1)
#if CMK_TASKQUEUE
         + (CpvAccess(CsdTaskQueue)->head == CpvAccess(CsdTaskQueue)->tail ? 0 : 1)
#endif
      ;
}

void CmiRescaleSetNodes(int myNode, int numNodes) {
  Cmi_mynode = myNode;
  Cmi_numnodes = numNodes;
}
#else
#define CMI_COUNT_AM_SENT() ((void)0)
#endif

void CommRemoteHandler(comm_backend::Status status) {
  CmiMessageHeader *header = (CmiMessageHeader *)status.local_buf;
#if CMK_SHRINK_EXPAND
  if (_Cmi_rescalable)
    Cmi_amArrived.fetch_add(1, std::memory_order_relaxed);
#endif
  int destPE = header->destPE;
  if (destPE == CmiMessageDestPENode) {
    CmiNodeQueue->push(const_cast<void *>(status.local_buf));
  } else {
    CmiPushPE(CmiRankOf(destPE), status.size, const_cast<void *>(status.local_buf));
  }
}

void CmiCallHandler(int handler, void *msg) {
  CmiHandlerInfo h = CmiGetHandlerTable()->at(handler);
  if (h.userPtr) {
    h.exhdlr(msg, h.userPtr);
  } else {
    h.hdlr(msg);
  }
}

void converseRunPe(int rank, int everReturn) {
  char **CmiMyArgv;
  CmiMyArgv = CmiCopyArgs(Cmi_argv);

  // init state
  CmiInitState(rank);
  // init comm_backend
  comm_backend::initThread(rank, CmiMyNodeSize());

  #if CMK_TASKQUEUE
  // init per-PE task queue
  CpvInitialize(TaskQueue, CsdTaskQueue);
  CpvAccess(CsdTaskQueue) = TaskQueueCreate();

  // init task queue work-stealing callbacks
  CmiTaskQueueInit();
  #endif

  // before the slot table is built: the seed balancer may ask for a slot
  CldModuleInit(CmiMyArgv);

  CmiQueueRegisterInitThread();

  CfutureModuleInit();
  // registers handlers, so at the same place on every PE of every process
  CmiRegionPeInit();

  Cmi_exitHandler = CmiRegisterHandler(CmiExitHandler);
  collectiveInit();
  // CCS: handler registration on every PE; PE 0 opens the server socket when
  // ++server (or ++server-port / ++server-auth) is given.
  CcsInit(CmiMyArgv);
  // Cmi_multicastHandler = CmiRegisterHandler(CmiMulticastHandler);

  // A global barrier to ensure all global structs are initialized
  //printf("[DBG] pe %d rank %d: converseRunPe nodebarrier1 start\n", CmiMyPe(), rank); fflush(stdout);
  comm_backend::init_mempool();
  CmiNodeBarrier();
  //printf("[DBG] pe %d rank %d: converseRunPe nodebarrier1 done\n", CmiMyPe(), rank); fflush(stdout);
  if (rank == 0) {
    //printf("[DBG] pe %d: converseRunPe global barrier start\n", CmiMyPe()); fflush(stdout);
    comm_backend::barrier();
    //printf("[DBG] pe %d: converseRunPe global barrier done\n", CmiMyPe()); fflush(stdout);
  }
  //printf("[DBG] pe %d rank %d: converseRunPe nodebarrier2 start\n", CmiMyPe(), rank); fflush(stdout);
  CmiNodeBarrier();
  //printf("[DBG] pe %d rank %d: converseRunPe nodebarrier2 done\n", CmiMyPe(), rank); fflush(stdout);

  // Before CthInit: a migratable thread's stack comes out of an Isomalloc
  // context, so the global address range has to be negotiated first. The
  // negotiation is a node reduction, so this also has to be after
  // collectiveInit above.
  if (CmiIsomallocInitFn)
    CmiIsomallocInitFn(CmiMyArgv);

  CthInit(CmiMyArgv);
  CthSchedInit();

  CpvInitialize(int, isHelperOn);
  // Every worker thread is a CkLoop/OpenMP helper by default, matching Converse
  // (charm/src/conv-core/convcore.C).  With this 0, CkLoop_Parallelize dispatches
  // no work at all: SingleHelperStealWork() returns early on every helper and the
  // fan-out loops skip every PE via CpvAccessOther(isHelperOn, i), so the calling
  // PE silently executes all chunks itself.  Correct results, zero speedup.
  CpvAccess(isHelperOn) = 1;
  CmiMemoryWriteFence();

  // Shared-memory IPC between processes that share a host. The flags are
  // always consumed; the pool is only built when the program asked for it
  // with +ipc, because it costs a segment per process and a startup
  // exchange. It needs to know which processes share a host, which is what
  // CmiInitCPUTopology works out -- without it every process looks like its
  // own host and the pool would never be used.
  CmiIpcCliInit(CmiMyArgv);
  if (CmiIpcRequested()) {
    CmiInitCPUTopology(CmiMyArgv);
    CmiIpcStartup();
  }

  if (CmiTraceFn)
    CmiTraceFn(CmiMyArgv);

  /*Converse modes:
  * usched=0, initret/everReturn=0: normal mode, converse starts scheduler for you
  * usched=1, initret/everReturn=0: user-driven scheduling, user calls scheduler
  * in startfn, then exits
  * usched=1, initret/everReturn=1: ConverseInit returns without calling startfn
  * on rank 0, still calls startfn on other ranks (used by namd)
  *
  * Interop (CharmLibInterOperate, set by CharmBeginInit before ConverseInit):
  * after startfn, rank 0 returns from ConverseInit to the user's main, and the
  * other ranks return to converseRunPeThread, which runs one scheduler pass per
  * StartCharmScheduler phase (see interopWorkerLoop). Nobody calls
  * ConverseExit here; CharmLibExit ends the run. argv stays allocated because
  * Charm keeps pointers into it.
  *
  * Return-on-exit (CmiInteropReturnOnExit, MPI interop through CharmLibInit):
  * interop as above, but ConverseExit returns instead of ending the process.
  * Ranks > 0 then call ConverseInteropFinalize and return from their threads;
  * rank 0 calls it from CharmLibExit, joins them, and returns to the user.
  */

  // The caller (initret, interop) gets argv without the options the PEs
  // consumed. Every rank copied argv before the node barriers above.
  if (rank == 0) for (int i = 0; (Cmi_argv[i] = CmiMyArgv[i]) != nullptr; i++) {}

  if(!everReturn)
  {
#if CMK_SHRINK_EXPAND
    if (_Cmi_rescalable)
      CmiRescaleSaveStart(CmiMyArgv);
#endif
    Cmi_startfn(CmiGetArgc(CmiMyArgv), CmiMyArgv);
#if CMK_SHRINK_EXPAND
    if (_Cmi_rescalable) {
      _Cmi_startFnReturned = true;
      CmiHandlerCheckStartupReplay();
      CmiRescaleStarted();
    }
#endif
    if (Cmi_usched == 0) {
      CsdScheduler();
    }
    if (CharmLibInterOperate) {
      // Charm++ parses its options in the start function, so the caller of
      // ConverseInit gets rank 0's argv as it is now.
      if (rank == 0) for (int i = 0; (Cmi_argv[i] = CmiMyArgv[i]) != nullptr; i++) {}
      return;
    }
    CmiFreeArgs(CmiMyArgv);
    ConverseExit();
  }
  else CmiFreeArgs(CmiMyArgv);

  /*
  // Wait for all PEs on this node to finish
  CmiNodeBarrier();

  // Finalize comm_backend
  comm_backend::exitThread();
  */
}

static void CmiJoinPeThreads();

// Node teardown, called once by every PE thread after it has stopped
// scheduling. Each thread drops its thread-local comm state; ranks > 0 then
// return. Rank 0 waits for all of them, finalizes the comm backend and frees
// the node's queues and handler tables. In return-on-exit mode it first joins
// the other PE threads, which return right after this call, so it can also
// free their per-PE queues and handler vectors.
static void CmiNodeTeardown(const char *caller) {
  static std::atomic<int> arrived{0};
#if CMI_MSG_FREE_CHECKS
  CmiFreedRingDrain();
#endif
#if CMK_SHRINK_EXPAND
  rescale_join::close();
#endif
  comm_backend::exitThread();
  int n = std::atomic_fetch_add_explicit(&arrived, 1, std::memory_order_release) + 1;
  if (n > CmiMyNodeSize())
    CmiAbort("%s called more than once per PE", caller);
  if (CmiMyRank() != 0)
    return;
  // progress() so that backend completions still owed to this node can finish
  while (std::atomic_load_explicit(&arrived, std::memory_order_acquire) < CmiMyNodeSize())
    comm_backend::progress();
  if (CmiInteropReturnOnExit)
    CmiJoinPeThreads();
  comm_backend::exit();
  if (CmiInteropReturnOnExit) {
    for (int r = 0; r < CmiMyNodeSize(); r++) {
      delete Cmi_queues[r];
      delete CmiHandlerTable[r];
#if CMK_SHRINK_EXPAND
      delete Cmi_handlerRegisteredFn[r];
#endif
    }
  }
  delete[] Cmi_queues;
  delete CmiNodeQueue;
  delete[] CmiHandlerTable;
  Cmi_queues = nullptr;
  CmiNodeQueue = nullptr;
  CmiHandlerTable = nullptr;
#if CMK_SHRINK_EXPAND
  // The current pass's argv was freed before ConverseExit; the first pass's
  // copy is freed here.
  for (int r = 0; r < CmiMyNodeSize(); r++) CmiFreeArgs(Cmi_startArgv[r]);
  delete[] Cmi_handlerRegisteredFn;
  delete[] Cmi_handlerReplayNext;
  delete[] Cmi_handlerStartupCount;
  delete[] Cmi_startArgv;
  delete[] Cmi_passArgv;
  delete[] Cmi_handlerStartBase;
  Cmi_handlerRegisteredFn = nullptr;
  Cmi_handlerReplayNext = nullptr;
  Cmi_handlerStartupCount = nullptr;
  Cmi_startArgv = nullptr;
  Cmi_passArgv = nullptr;
  Cmi_handlerStartBase = nullptr;
#endif
}

/* CmiSetExitHook (converse.h). Process-wide, so that it holds before
   ConverseInit. */
static std::atomic<CmiExitHookFn> exitHook{nullptr};

void CmiSetExitHook(CmiExitHookFn hook) { exitHook.store(hook); }

// Before any PE thread exists, or on the only PE of each process. The backend
// goes first: the hook may finalize what it runs on (MPI).
void CmiStartupExit(void) {
  comm_backend::exit();
  CmiExitHookFn hook = exitHook.load();
  if (hook != nullptr)
    hook(1);
  exit(1);
}

//function to exit converse and terminate the program
//waits for all threads to call, then does cleanup on rank 0
void ConverseExit(int exitcode)
{
#if CMK_SHRINK_EXPAND
  // See doc/internals/rescale.md, "Exit against the rescale point".
  if (CmiRescalePending())
    CmiAbort("ConverseExit: reached with a rescale pending. One PE must "
             "sequence exit and rescale: no exit until the survivor pass has "
             "run, or withdraw the request first.\n");
  _Cmi_exitStarted.store(true, std::memory_order_relaxed);
#endif
  CldCallback();
  // increment number of PEs ready for exit
  std::atomic_fetch_add_explicit(&numPEsReadyForExit, 1, std::memory_order_release);
  // we need everyone to spin unlike old converse to be able to exit threads
  while (std::atomic_load_explicit(&numPEsReadyForExit, std::memory_order_acquire) != CmiMyNodeSize()) {
    // make progress while waiting so network progress can continue
    comm_backend::progress();
  }

  // At this point all threads on the node are ready to exit. We must perform
  // the inter-node barrier while per-thread communication contexts are still
  // alive so that progress() can drive completion. To coordinate that,
  // rank 0 performs the inter-node barrier and then notifies other threads
  // (via an atomic) that the barrier is complete. After the notification,
  // every thread runs CmiNodeTeardown, and rank 0 exits the process.

  static std::atomic<int> barrier_done{0};

  if (CmiMyRank() == 0) {
    // hand the network the sends the backend still holds, so that messages
    // sent just before exit are not dropped
    comm_backend::flushSends(true);
    // participate in the global barrier (blocks until other nodes arrive)
    comm_backend::barrier();
#if CMK_SHRINK_EXPAND
    // joins the rescale point's allreduce with a vote of 0; aborts if a
    // process is at the rescale point
    if (_Cmi_rescalable)
      CmiRescaleExitVote();
#endif
    // let other local threads know barrier has completed
    barrier_done.store(1, std::memory_order_release);
  } else {
    // other threads help make progress until rank 0 finishes the barrier
    while (std::atomic_load_explicit(&barrier_done, std::memory_order_acquire) == 0) {
      comm_backend::progress();
    }
  }

  // Return-on-exit mode: the barriers are done; stop the scheduler and return.
  // ConverseInteropFinalize does the teardown.
  if (CmiInteropReturnOnExit) {
    CsdExitScheduler();
    return;
  }

  CmiNodeTeardown("ConverseExit");
  if (CmiMyRank() == 0) {
    CmiExitHookFn hook = exitHook.load();
    if (hook != nullptr)
      hook(exitcode);
    exit(exitcode);
  }
  // Ranks > 0 block here; rank 0 ends the process.
  while (true)
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
}

// Return-on-exit teardown. Ranks > 0 call it from interopWorkerLoop, rank 0
// once from CharmLibExit, each after its last CsdScheduler pass and the
// CmiNodeAllBarrier that follows it. Rank 0 returns once the node is torn
// down and the other PE threads are joined; the process keeps running.
void ConverseInteropFinalize() {
  CmiNodeTeardown("ConverseInteropFinalize");
  CmiRestoreTerminateHandler();
}

#if CMK_SHRINK_EXPAND
void CmiRescaleLeave(void) {
  CmiNodeTeardown("CmiRescaleLeave");
  CmiRestoreTerminateHandler();
}
#endif

void StartInteropScheduler();

// Interop on ranks > 0, as in classic machine-smp.C's call_startfn. Rank 0
// runs the user's main, which calls StartCharmScheduler once per phase
// (barrier, scheduler, barrier); each iteration here is the matching
// (scheduler, barrier, barrier), with the trailing barrier pairing with the
// next phase's leading one. CharmLibExit sets _cleanUp before its own
// barrier, so the loop sees it at the right iteration and joins the final
// scheduler pass, where the exit broadcast reaches ConverseExit.
static void interopWorkerLoop() {
  while (!_cleanUp.load()) {
    StartInteropScheduler();
    CmiNodeAllBarrier();
  }
  CsdScheduler(-1);
  CmiNodeAllBarrier();
  if (CmiInteropReturnOnExit)
    ConverseInteropFinalize();
}

// pthread entry trampoline for the PE threads created by CmiStartThreads.
// everReturn is 0 for ranks > 0, meaning these ranks call the start function
// and never return from ConverseInit, so this never returns in practice --
// except in interop mode, where converseRunPe returns and the thread follows
// rank 0's phases. In return-on-exit mode it then returns, and rank 0 joins
// the thread in ConverseInteropFinalize.
static void *converseRunPeThread(void *arg) {
  converseRunPe((int)(intptr_t)arg, 0);
  if (CharmLibInterOperate)
    interopWorkerLoop();
  return nullptr;
}

#ifdef _WIN32
static unsigned __stdcall converseRunPeThreadWin(void *arg) {
  CmiInstallThreadTerminateHandler(); // per thread under MSVC
  // An exception leaving this function reaches the CRT's noexcept thread
  // start, which calls std::terminate with no current exception.
  try {
    converseRunPeThread(arg);
  } catch (...) {
    CmiAbortCaughtException();
  }
  return 0;
}
#endif

// Handles of the PE threads for ranks 1 and up, for CmiJoinPeThreads.
#ifdef _WIN32
static std::vector<HANDLE> CmiPeThreads;
#else
static std::vector<pthread_t> CmiPeThreads;
#endif

void CmiStartThreads() {

  // PE thread stack size. macOS gives secondary threads only 512 KB of stack
  // by default, which can overflow for large stack frames, causing SIGBUS in
  // SMP runs. Match the 8 MB main-thread default there. Other platforms
  // inherit the system default (RLIMIT_STACK), so we leave it untouched.
  // Tunable on any platform via the CHARM_PE_STACKSIZE env var (in bytes;
  // 0 = leave the platform default).
  //
  // This is why the PE threads are created with pthread_create rather than
  // std::thread: standard C++ offers no way to set a thread's stack size.
  //
  // Unrelated to the +stacksize runtime option handled in threads.cpp: that
  // one sizes the user-level Cth (ULT) stacks, which are malloc'd blocks, not
  // these PE pthread stacks.
  size_t pe_stacksize = 0;
#if defined(__APPLE__) || defined(_WIN32)
  // Windows threads default to the 1 MB reserve in the executable's header.
  // This is only reserved address space there; pages are committed as the
  // stack grows.
  pe_stacksize = (size_t)8 * 1024 * 1024;
#endif
  const char *pe_stacksize_env = getenv("CHARM_PE_STACKSIZE");
  if (pe_stacksize_env != nullptr)
    pe_stacksize = (size_t)strtoul(pe_stacksize_env, nullptr, 0);

#ifdef _WIN32
  for (int i = 1; i < Cmi_mynodesize; i++) {
    uintptr_t th = _beginthreadex(
        nullptr, (unsigned)pe_stacksize, converseRunPeThreadWin,
        (void *)(intptr_t)i,
        pe_stacksize > 0 ? STACK_SIZE_PARAM_IS_A_RESERVATION : 0, nullptr);
    if (th == 0)
      CmiAbort("CmiStartThreads: _beginthreadex: %s (%d)", strerror(errno),
               errno);
    CmiPeThreads.push_back((HANDLE)th);
  }
#else
  // Create threads for ranks 1 and up, run rank 0 on main thread (like original Converse)
  for (int i = 1; i < Cmi_mynodesize; i++) {
    pthread_attr_t attr;
    int err = pthread_attr_init(&attr);
    if (err != 0)
      CmiAbort("CmiStartThreads: pthread_attr_init: %s (%d)", strerror(err),
               err);
    // Joinable (the default). Only return-on-exit mode joins them; otherwise
    // they never return, and the process ends in ConverseExit.
    if (pe_stacksize > 0) {
      err = pthread_attr_setstacksize(&attr, pe_stacksize);
      if (err != 0)
        CmiAbort("CmiStartThreads: pthread_attr_setstacksize(%zu): %s (%d)",
                 pe_stacksize, strerror(err), err);
    }
    pthread_t pid;
    err = pthread_create(&pid, &attr, converseRunPeThread,
                         (void *)(intptr_t)i);
    if (err != 0)
      CmiAbort("CmiStartThreads: pthread_create: %s (%d)", strerror(err), err);
    pthread_attr_destroy(&attr);
    CmiPeThreads.push_back(pid);
  }
#endif

}

// Rank 0, return-on-exit mode: wait for the other PE threads to finish.
static void CmiJoinPeThreads() {
#ifdef _WIN32
  for (HANDLE h : CmiPeThreads) {
    WaitForSingleObject(h, INFINITE);
    CloseHandle(h);
  }
#else
  for (pthread_t t : CmiPeThreads) {
    int err = pthread_join(t, nullptr);
    if (err != 0)
      CmiAbort("CmiJoinPeThreads: pthread_join: %s (%d)", strerror(err), err);
  }
#endif
  CmiPeThreads.clear();
}

// Counts the conversions in a +stdout format, all of which receive the
// partition number. Returns -1 if one of them could not take an int (a
// length modifier, %s, %f, ...), since passing it an int would be undefined.
static int stdoutFormatConversions(const char *fmt) {
  int n = 0;
  for (const char *p = fmt; *p; p++) {
    if (*p != '%')
      continue;
    if (*++p == '%')
      continue;
    while (*p && strchr("-+ #0", *p))
      p++;
    while (*p >= '0' && *p <= '9')
      p++;
    if (*p == '.')
      for (p++; *p >= '0' && *p <= '9'; p++)
        ;
    if (*p == '\0' || !strchr("diouxX", *p))
      return -1;
    n++;
  }
  return n;
}

// +stdout <format>: each process writes its stdout to a file of its own
// partition, as classic Converse does (machine-common-core.C). Every %d (up to
// three) in <format> becomes the partition number; a format without one gets
// ".<partition>" appended, so +stdout log gives log.0, log.1, ... The file is
// opened for appending; stderr is left alone. Must run after the partitions
// are set up and before any PE starts, so that everything the application
// prints lands in the file.
static void CmiRedirectStdout(char **argv) {
  char *base;
  if (!CmiGetArgStringDesc(argv, "+stdout", &base,
                           "base filename to redirect partition stdout to"))
    return;

  const int part = CmiMyPartition();
  const int nconv = stdoutFormatConversions(base);
  if (nconv < 0 || nconv > 3) {
    // Every process reaches the same verdict and exits. Each one reports:
    // a launcher may kill the others as soon as the first exits, so a
    // message from one chosen process could be lost.
    fprintf(stderr,
            "Rank %d: Error: +stdout %s: the file name may contain up to "
            "three integer conversions (%%d) for the partition number, and "
            "no other %% conversion (write %%%% for a literal %%)\n",
            _Cmi_mynode_global, base);
    exit(1);
  }

  // The format was checked above: every conversion takes an int.
  std::vector<char> name(snprintf(nullptr, 0, base, part, part, part) + 1);
  snprintf(name.data(), name.size(), base, part, part, part);
  std::string path(name.data());
  if (nconv == 0)
    path += "." + std::to_string(part);

  if (part == 0 && Cmi_mynode == 0 && !quietMode)
    printf("Redirecting stdout to files %s through %d\n", path.c_str(),
           CmiNumPartitions() - 1);
  // Whatever is still buffered was printed before the redirection and belongs
  // on the original stdout.
  fflush(stdout);
  if (!freopen(path.c_str(), "a", stdout)) {
    fprintf(stderr, "Rank %d failed redirecting stdout to file %s: %s\n",
            _Cmi_mynode_global, path.c_str(), strerror(errno));
    CmiAbort("Error redirecting stdout to file.");
  }
}

// argument form: ./prog +pe <N>
// TODO: this function need error checking
// TODO: the input parsing, cmi_arg parsing is not done/robust
#if CMK_SHRINK_EXPAND
static void ConverseInitSurvivor(CmiStartFn fn);
#endif

#if defined(__GLIBC__) && !defined(RECONVERSE_USE_JEMALLOC)
// Processes with at least this many PEs get the glibc malloc tuning by default.
static const int glibcTunedMallocMinPes = 8;

// One of the glibc malloc settings that the tuning sets; see "glibc malloc
// tuning" in README.md for the values.
struct GlibcMallocSetting {
  int param;           // mallopt parameter
  long value;          // tuned value
  const char *shown;   // the value in the startup line
  const char *name;    // in the startup line
  const char *tunable; // GLIBC_TUNABLES name
  const char *envVar;  // glibc's environment variable for the same setting
};

static const GlibcMallocSetting glibcMallocSettings[] = {
    {M_MMAP_THRESHOLD, 32L << 20, "32 MB", "mmap threshold",
     "glibc.malloc.mmap_threshold", "MALLOC_MMAP_THRESHOLD_"},
    {M_TRIM_THRESHOLD, 32L << 20, "32 MB", "trim threshold",
     "glibc.malloc.trim_threshold", "MALLOC_TRIM_THRESHOLD_"},
    // below the size of a thread's heap (64 MB), so that glibc can unmap empty ones
    {M_TOP_PAD, 32L << 20, "32 MB", "top pad", "glibc.malloc.top_pad",
     "MALLOC_TOP_PAD_"},
};

// True if the environment sets this setting, through its variable or GLIBC_TUNABLES
// (name=value pairs separated by ':').
static bool glibcMallocSetByEnv(const GlibcMallocSetting &s) {
  const char *v = getenv(s.envVar);
  if (v && *v)
    return true;
  const size_t n = strlen(s.tunable);
  for (const char *t = getenv("GLIBC_TUNABLES"); t && *t;) {
    if (strncmp(t, s.tunable, n) == 0 && t[n] == '=')
      return true;
    t = strchr(t, ':');
    if (t)
      t++;
  }
  return false;
}

// Sets each setting that the environment does not set, and returns the
// startup line in line. Returns false if mallopt rejected a value.
static bool tuneGlibcMalloc(std::string &line) {
  std::string tuned, fromEnv;
  bool ok = true;
  for (const GlibcMallocSetting &s : glibcMallocSettings) {
    if (glibcMallocSetByEnv(s)) {
      fromEnv += fromEnv.empty() ? "" : ", ";
      fromEnv += s.name;
    } else {
      ok = mallopt(s.param, s.value) != 0 && ok;
      tuned += tuned.empty() ? "" : ", ";
      tuned += std::string(s.name) + " " + s.shown;
    }
  }
  if (tuned.empty()) {
    line = "glibc malloc: " + fromEnv + " from the environment; not tuned";
  } else {
    line = "glibc malloc tuned: " + tuned;
    if (!fromEnv.empty())
      line += "; from the environment: " + fromEnv;
    line += " (+noglibc_tuned_malloc: glibc defaults)";
  }
  return ok;
}
#endif

// Classic Charm++ layout options and charmrun's sizes except ++p, which
// Reconverse does not act on. Returns the error for the first one found in
// argv, or an empty string. Their descriptions are NULL, which keeps them out
// of the usage text.
static std::string classicLayoutOptionError(char **argv) {
  static const char *const useLauncher =
      "start processes with your launcher (lcrun -n, srun, mpirun) and give "
      "the size with +pe (total) or +ppn";
  static const char *const noCommThread =
      "give the size with +pe (total) or +ppn (per process); there is no "
      "communication thread in 9.0";
  static const char *const giveSize = "give the size with +pe or +ppn";
  struct Refused {
    const char *name; // without its "+" or "++"
    bool takesCount;
    const char *remedy;
  };
  static const Refused refused[] = {
      {"oneWthPerHost", false, noCommThread},
      {"oneWthPerSocket", false, noCommThread},
      {"oneWthPerCore", false, noCommThread},
      {"oneWthPerPU", false, noCommThread},
      {"auto-provision", false, giveSize},
      {"autoProvision", false, giveSize},
      {"processPerHost", true, useLauncher},
      {"processPerSocket", true, useLauncher},
      {"processPerCore", true, useLauncher},
      {"processPerPU", true, useLauncher},
      {"numHosts", true, useLauncher}};
  int count = 0;
  for (const Refused &r : refused)
    for (const char *prefix : {"+", "++"}) {
      const std::string opt = std::string(prefix) + r.name;
      if (r.takesCount ? CmiGetArgIntDesc(argv, opt.c_str(), &count, nullptr)
                       : CmiGetArgFlagDesc(argv, opt.c_str(), nullptr))
        return opt + " is a classic Charm++ option, not used by Reconverse: " +
               r.remedy;
    }
  for (const char *opt : {"++n", "++np", "+n", "+np"})
    if (CmiGetArgIntDesc(argv, opt, &count, nullptr))
      return std::string(opt) + " " + std::to_string(count) +
             " is charmrun's number of processes, not used by Reconverse: " +
             useLauncher;
  return std::string();
}

void ConverseInit(int argc, char **argv, CmiStartFn fn, int usched,
                  int initret) {
#if CMK_SHRINK_EXPAND
  if (_Cmi_rescalePass > 0) {
    ConverseInitSurvivor(fn);
    return;
  }
  argv = CmiRescaleJoinOptions(argv);
#endif
  // glibc malloc tuning, applied below once the number of PEs per process is
  // known. The flags are parsed on every platform so they never reach the
  // application's argv; they have an effect only with glibc.
  bool glibcTunedMalloc = CmiGetArgFlagDesc(
      argv, "+glibc_tuned_malloc",
      "raise glibc's mmap/trim/top-pad malloc thresholds (glibc only)");
  bool glibcUntunedMalloc = CmiGetArgFlagDesc(
      argv, "+noglibc_tuned_malloc",
      "keep glibc's default malloc thresholds (glibc only)");
  if (CmiGetArgFlag(argv, "+no_glibc_tuned_malloc"))
    glibcUntunedMalloc = true;
  // ++quiet suppresses CmiPrintf output and the Charm++ startup banners
  // (charm reads quietModeRequested). The flag is removed from argv here so
  // it never reaches the application.
  if (CmiGetArgFlagDesc(argv, "++quiet", "Omit non-error runtime messages"))
    quietModeRequested = quietMode = 1;
  // Stack traces on fatal signals (see backtrace.cpp); +truecrash opts out.
  CmiInitCrashHandlers(argv);
  // Run size options. Exactly one of these may be given:
  //   +pe <N>  : total number of PEs across all processes
  //   +ppn <N> : number of PEs per process (also spelled ++ppn)
  //   +p <N>   : same as +ppn; with several processes, process 0 prints a
  //              line that gives the total and points to +pe
  // If none is given, we default to one PE per process.
  int totalPes = 0;      // value of +pe
  int pesPerProcess = 0; // value of +ppn or +p
  int plusPeSet = CmiGetArgInt(argv, "+pe", &totalPes);
  int plusPSet = CmiGetArgInt(argv, "+p", &pesPerProcess);
  int plusPPNSet = CmiGetArgInt(argv, "+ppn", &pesPerProcess);
  plusPPNSet += CmiGetArgIntDesc(argv, "++ppn", &pesPerProcess,
                                 "same as +ppn");
  // reported with the size errors below, once the process count is known
  std::string classicLayoutError = classicLayoutOptionError(argv);
  int charmrunPes = 0; // value of charmrun's ++p
  const int charmrunPesSet =
      CmiGetArgIntDesc(argv, "++p", &charmrunPes, nullptr);
  Cmi_argvcopy = CmiCopyArgs(argv); // init for tracing

  CmiSaveInitThreadMask();
  comm_backend::init(argv);
  CmiRestoreInitThreadMask();
  Cmi_mynode = comm_backend::getMyNodeId();
  Cmi_numnodes = comm_backend::getNumNodes();
  comm_backend::barrier();
  Cmi_startPoint = CmiClock::now();
  Cmi_startSystemTime =
      std::chrono::duration<double>(
          std::chrono::system_clock::now().time_since_epoch())
          .count();
  RDMAInit(argv);
  // Validate the run size options. Every process runs the same checks, but only
  // global PE 0 (rank 0 of node 0, which is this thread) reports the failure.
  // All of these are fatal, so every process exits.
  const char *sizeArgError = nullptr;
  // whether the checks below accept n as the value of +pe
  const auto validTotal = [](int n) {
    return n >= Cmi_numnodes && n % Cmi_numnodes == 0;
  };
  if (charmrunPesSet && classicLayoutError.empty())
    classicLayoutError =
        "++p " + std::to_string(charmrunPes) +
        " is charmrun's total number of PEs, not used by Reconverse: " +
        (validTotal(charmrunPes)
             ? "use +pe " + std::to_string(charmrunPes)
             : std::string("give the total with +pe, as a multiple of the "
                           "number of processes,")) +
        " and start processes with your launcher (lcrun -n, srun, mpirun)";
  if (!classicLayoutError.empty())
    sizeArgError = classicLayoutError.c_str();
  else if (plusPeSet + plusPSet + plusPPNSet > 1)
    sizeArgError =
        "only one of +pe, +ppn and +p may be specified (++ppn is the same as "
        "+ppn): give the total with +pe alone and start processes with your "
        "launcher (lcrun -n, srun, mpirun)";
  else if (plusPeSet && totalPes < 1)
    sizeArgError = "+pe must be at least 1";
  else if ((plusPPNSet || plusPSet) && pesPerProcess < 1)
    sizeArgError = "+ppn/+p must be at least 1";
  else if (plusPeSet && totalPes < Cmi_numnodes)
    // Need to discuss this with the team
    sizeArgError =
        "Number of PEs must be greater than or equal to number of nodes";
  else if (plusPeSet && totalPes % Cmi_numnodes != 0)
    sizeArgError = "Number of PEs must be a multiple of number of nodes";
  if (sizeArgError != nullptr) {
    if (Cmi_mynode == 0)
      CmiError("Error: %s\n", sizeArgError);
    // This is the thread that called ConverseInit; no PE thread exists yet.
    CmiStartupExit();
  }

  // Now that the number of processes is known, derive the total PE count and
  // the per-process PE count from whichever option was given.
  if (plusPeSet) {
    Cmi_npes = totalPes;
    Cmi_mynodesize = totalPes / Cmi_numnodes;
  } else if (plusPPNSet || plusPSet) {
    Cmi_mynodesize = pesPerProcess;
    Cmi_npes = pesPerProcess * Cmi_numnodes;
  } else {
    Cmi_mynodesize = 1;
    Cmi_npes = Cmi_numnodes;
  }
  comm_backend::checkThreads(Cmi_mynodesize);
#if defined(__GLIBC__) && !defined(RECONVERSE_USE_JEMALLOC)
  // Before any PE thread starts.
  std::string glibcMallocLine;
  bool glibcMallocOk = true;
  if (!glibcUntunedMalloc &&
      (glibcTunedMalloc || Cmi_mynodesize >= glibcTunedMallocMinPes))
    glibcMallocOk = tuneGlibcMalloc(glibcMallocLine);
#else
  (void)glibcTunedMalloc;
  (void)glibcUntunedMalloc;
#endif

  if (Cmi_mynode == 0)
  {
    std::string processType = (Cmi_numnodes == 1) ? "process" : "processes";
    std::string peType = (Cmi_npes == 1) ? "PE" : "PEs";
    std::string ppnType = (Cmi_mynodesize == 1) ? "PE per process" : "PEs per process";
      CmiPrintf("Reconverse> Starting Reconverse with %d %s, %d %s (1 PE = 1 thread), and %d %s\n",
           Cmi_numnodes, processType.c_str(), Cmi_npes, peType.c_str(), Cmi_mynodesize, ppnType.c_str());
    // +pe N is suggested only where it is accepted
    if (plusPSet && Cmi_numnodes > 1) {
      if (validTotal(pesPerProcess))
        CmiPrintf("Reconverse> +p %d means %d %s (%d in all); "
                  "for %d in total, use +pe %d.\n",
                  pesPerProcess, pesPerProcess, ppnType.c_str(), Cmi_npes,
                  pesPerProcess, pesPerProcess);
      else
        CmiPrintf("Reconverse> +p %d means %d %s (%d in all).\n",
                  pesPerProcess, pesPerProcess, ppnType.c_str(), Cmi_npes);
    }
    CmiCheckCacheLineSize();
#ifdef RECONVERSE_USE_JEMALLOC
    {
      // jemalloc is the active allocator when a malloc call made through the
      // global symbol advances the thread.allocated counter of the jemalloc
      // that global lookup finds (mallctl is exported only by jemalloc).
      // An address comparison of malloc and mallctl is not used because a
      // non-PIE executable that takes &malloc defines a canonical PLT entry
      // for it, and dlsym then returns that entry in the executable.
      typedef int (*mallctl_fn)(const char *, void *, size_t *, void *, size_t);
      mallctl_fn ctl = (mallctl_fn)dlsym(RTLD_DEFAULT, "mallctl");
      bool active = false;
      if (ctl) {
        uint64_t before = 0, after = 0;
        size_t sz = sizeof(uint64_t);
        void *(*volatile mallocFn)(size_t) = malloc;
        if (ctl("thread.allocated", &before, &sz, nullptr, 0) == 0) {
          void *p = mallocFn(4096);
          sz = sizeof(uint64_t);
          active = ctl("thread.allocated", &after, &sz, nullptr, 0) == 0 &&
                   after - before >= 4096;
          free(p);
        }
      }
      Dl_info info = {};
      if (active && dladdr((void *)ctl, &info) && info.dli_fname) {
        const char *base = strrchr(info.dli_fname, '/');
        CmiPrintf("Reconverse> allocator: jemalloc (malloc resolves to %s)\n",
               base ? base + 1 : info.dli_fname);
      } else if (active) {
        CmiPrintf("Reconverse> allocator: jemalloc (malloc resolves to unknown)\n");
      } else {
        void *m = dlsym(RTLD_DEFAULT, "malloc");
        bool found = m && dladdr(m, &info) && info.dli_fname;
        fprintf(stderr,
                "Reconverse> WARNING: built with RECONVERSE_USE_JEMALLOC but "
                "malloc resolves to %s; jemalloc is not in use\n",
                found ? info.dli_fname : "unknown");
      }
    }
#endif
#if defined(__GLIBC__) && !defined(RECONVERSE_USE_JEMALLOC)
    if (!glibcMallocOk)
      fprintf(stderr, "Reconverse> WARNING: glibc mallopt rejected a malloc "
                      "threshold setting; glibc defaults may be in effect\n");
    else if (!glibcMallocLine.empty())
      CmiPrintf("Reconverse> %s\n", glibcMallocLine.c_str());
#endif
  }
  Cmi_nodestart = Cmi_mynode * Cmi_mynodesize;
#if CMK_SHRINK_EXPAND
  // A rescalable run has one PE per process. See doc/internals/rescale.md,
  // "The resume path".
  if (_Cmi_rescalable && Cmi_mynodesize != 1) {
    if (Cmi_mynode == 0)
      CmiError(
          "Error: a rescalable run (ConverseInitRescalable, shrink/expand) "
          "needs one PE per process, and this one has %d PEs per process. "
          "Start it with +ppn 1, or +pe equal to the number of processes. "
          "Several PEs per process is a later phase of shrink/expand.\n",
          Cmi_mynodesize);
    CmiStartupExit();
  }
#endif
  // register am handlers
  g_amHandler = comm_backend::registerAmHandler(CommRemoteHandler);
  // regions and counters: the counter table and the attachment table
  CmiRegionNodeInit(argv);

#ifdef RECONVERSE_ENABLE_CPU_AFFINITY
  CmiInitHwlocTopology();
#endif

#if CMI_MSG_FREE_CHECKS
  CmiFreedRingInitArgs(argv);
#endif
  backend_poll_freq = BACKEND_POLL_FREQ_DEFAULT;
  CmiGetArgInt(argv, "+backend_poll_freq", &backend_poll_freq);
  thread_queue_max = 16;
  CmiGetArgIntDesc(argv, "+thread_queue_max", &thread_queue_max,
                   "old scheduler: after N consecutive thread-queue messages, run one from the priority queue");
  if (thread_queue_max < 1) thread_queue_max = 1;
  thread_queue_per_producer = CmiGetArgFlagDesc(argv, "+thread_queue_per_producer",
      "PE thread queues keep one sub-queue per producer (moodycamel) instead of one shared FIFO");
  node_queue_max = 16;
  CmiGetArgIntDesc(argv, "+node_queue_max", &node_queue_max,
                   "after N consecutive node-queue messages, run one of the PE's own");
  if (node_queue_max < 1) node_queue_max = 1;
  if (backend_poll_freq < 1) backend_poll_freq = 1;
  backend_poll_thread = 1; // default to every thread
  CmiGetArgInt(argv, "+backend_poll_thread", &backend_poll_thread);
  if (backend_poll_thread < 1) backend_poll_thread = 1;

  // must precede CmiQueueRegisterInitThread(), and so CmiStartThreads()
  CmiSchedulerInitArgs(argv);
  if (Cmi_mynode == 0 && CmiSchedulerIsOld())
    printf("Reconverse> Using the original scheduler (+old-scheduler); queue "
           "registration is disabled\n");
#ifdef ATOMIC_QUEUE_ENABLED // without it, the queues are mutex FIFOs either way
  if (Cmi_mynode == 0 && thread_queue_per_producer)
    printf("Reconverse> PE thread queues keep one sub-queue per producer "
           "(+thread_queue_per_producer)\n");
#endif
  if (Cmi_mynode == 0 && CmiSchedulerIsRandomized()) {
    printf("Reconverse> Randomized message queue (+randomized_msgq, seed "
           "%llu): priorities, FIFO order and [expedited] are not "
           "respected.\n",
           (unsigned long long)_Cmi_randomizedSeed);
    if (!_Cmi_randomizedSeedGiven && Cmi_numnodes > 1)
      printf("Reconverse> That seed is process 0's, from its clock; the %d "
             "other process%s drew their own. Pass +randomized_seed <N> to "
             "use one seed everywhere.\n",
             Cmi_numnodes - 1, Cmi_numnodes == 2 ? "" : "es");
  }

  // Classic Converse options with nothing to act on here. They are removed, so
  // that they neither reach the program nor stop it.
  char *commap = nullptr;
  bool commapGiven = false, idlepollGiven = false;
  while (CmiGetArgStringDesc(argv, "+commap", &commap,
                             "ignored: there are no communication threads"))
    commapGiven = true;
  while (CmiGetArgFlagDesc(argv, "+idlepoll", "ignored: idle PEs never sleep"))
    idlepollGiven = true;
  if (Cmi_mynode == 0 && commapGiven)
    printf("Reconverse> +commap ignored: there are no communication threads to "
           "bind.\n");
  if (Cmi_mynode == 0 && idlepollGiven)
    printf("Reconverse> +idlepoll ignored: idle PEs never sleep.\n");

  Cmi_argv = argv;
  Cmi_startfn = fn;
  // CharmLibInterOperate is not reset here: CharmBeginInit sets it before
  // calling ConverseInit, and it is zero-initialized for everyone else.
  // Ranks > 0 call ConverseInteropFinalize only from interopWorkerLoop.
  if (CmiInteropReturnOnExit && !CharmLibInterOperate)
    CmiAbort("CmiInteropReturnOnExit requires CharmLibInterOperate");
  Cmi_usched = usched;
  Cmi_initret = initret;

#if CMK_SHRINK_EXPAND
  // the options are parsed; the partitions are not created yet
  CmiRescaleStartupRefusal(argv);
#endif

#ifdef CMK_HAS_PARTITION
  CmiCreatePartitions(argv);
  #else
  _partitionInfo.type = PARTITION_SINGLETON;
  _partitionInfo.numPartitions = 1;
  _partitionInfo.myPartition = 0;
  _Cmi_numnodes_global = Cmi_numnodes;
  _Cmi_mynode_global = Cmi_mynode;
  _Cmi_numpes_global = Cmi_npes;
  Cmi_nodestartGlobal = _Cmi_mynode_global * Cmi_mynodesize;
  #endif

  // needs this process's partition, and has to precede the PE threads
  CmiRedirectStdout(argv);
#if CMK_SHRINK_EXPAND
  // again, now that _partitionInfo.numPartitions is set
  if (_Cmi_rescalable)
    CmiRescaleRefuseAtStartup();
#endif

  // allocate global arrays
  Cmi_queues = new ConverseQueue<void *> *[Cmi_mynodesize];
  Cmi_urgentQueues = new ConverseQueue<void *> *[Cmi_mynodesize];
  CmiHandlerTable = new std::vector<CmiHandlerInfo> *[Cmi_mynodesize];
  CmiNodeQueue = new ConverseNodeQueue<void *>();
#if CMK_SHRINK_EXPAND
  Cmi_handlerRegisteredFn = new std::vector<void *> *[Cmi_mynodesize]();
  Cmi_handlerReplayNext = new int[Cmi_mynodesize];
  Cmi_handlerStartupCount = new int[Cmi_mynodesize];
  Cmi_startArgv = new char **[Cmi_mynodesize]();
  Cmi_passArgv = new char **[Cmi_mynodesize]();
  Cmi_handlerStartBase = new int[Cmi_mynodesize]();
  for (int r = 0; r < Cmi_mynodesize; r++) {
    Cmi_handlerReplayNext[r] = -1;
    Cmi_handlerStartupCount[r] = 0;
  }
#endif

  //register queues
  //Node-level registration: an alternative to the per-PE registration done by
  //CmiQueueRegisterInitThread(). It builds g_handlers/g_groups, which the
  //scheduler loop does not read today, so it is left off rather than deleted.
  //CmiQueueRegisterInit();

  _smp_mutex = CmiCreateLock();
  CmiMemLock_lock = CmiCreateLock();

  // make sure the queues are allocated before PEs start sending messages around
  //if (Cmi_mynode == 0) { printf("[DBG] node 0: ConverseInit barrier start\n"); fflush(stdout); }
  comm_backend::barrier();
  //if (Cmi_mynode == 0) { printf("[DBG] node 0: ConverseInit barrier done\n"); fflush(stdout); }

  //launch threads on rank 1+
  CmiStartThreads();
  //run rank 0 on main thread
  converseRunPe(0, Cmi_initret);
}

#if CMK_SHRINK_EXPAND
// Called by converseRunPe just before the first pass's start function: saves a
// copy of the arguments and the handler table size.
void CmiRescaleSaveStart(char **argv) {
  const int rank = CmiMyRank();
  if (_Cmi_rescalePass != 0) return;
  Cmi_startArgv[rank] = CmiCopyArgs(argv);
  Cmi_passArgv[rank] = argv;
  Cmi_handlerStartBase[rank] = (int)CmiGetHandlerTable()->size();
}

// A PE's survivor pass: resets the PE's place in the job and its scheduler
// state, then runs the start function and the scheduler. It does not repeat
// the per-PE initialization of converseRunPe. See doc/internals/rescale.md,
// "The resume path".
static void converseResumePe(int rank) {
  // the PE's place in the job
  Cmi_state.pe = Cmi_nodestart + rank;
  Cmi_state.rank = rank;
  Cmi_state.node = Cmi_mynode;
  Cmi_myrank = rank;
  CmiSetIdle(false);
  CmiSetIdleTime(0.0);
  // clear a stop requested of the scheduler loop the rescale point left
  Cmi_state.stopFlag = 0;
  CpvAccess(interopExitFlag) = 0;
  // registrations replay from the first pass's start index
  Cmi_handlerReplayNext[rank] = Cmi_handlerStartBase[rank];
  // free the previous pass's copy of the arguments and make a new one
  CmiFreeArgs(Cmi_passArgv[rank]);
  char **argv = CmiCopyArgs(Cmi_startArgv[rank]);
  Cmi_passArgv[rank] = argv;
  _Cmi_startFnReturned = false;
  CldRescale();
  CmiNodeBarrier();
  CmiRescaleBindJoined();

  Cmi_startfn(CmiGetArgc(argv), argv);
  _Cmi_startFnReturned = true;
  CmiHandlerCheckStartupReplay();
  CsdScheduler();
  // as converseRunPe does before ConverseExit
  CmiFreeArgs(argv);
  Cmi_passArgv[rank] = nullptr;
  ConverseExit();
}

// ConverseInit on a survivor pass: sets the process's place in the job and
// runs rank 0's survivor pass. Everything else ConverseInit set up is kept.
// See doc/internals/rescale.md, "The resume path".
static void ConverseInitSurvivor(CmiStartFn fn) {
  Cmi_npes = Cmi_mynodesize * Cmi_numnodes;
  Cmi_nodestart = Cmi_mynode * Cmi_mynodesize;
  // one partition: a run with several cannot rescale
  _partitionInfo.partitionSize[0] = Cmi_numnodes;
  _Cmi_numnodes_global = Cmi_numnodes;
  _Cmi_mynode_global = Cmi_mynode;
  _Cmi_numpes_global = Cmi_npes;
  Cmi_nodestartGlobal = _Cmi_mynode_global * Cmi_mynodesize;
  Cmi_startfn = fn;
  if (_Cmi_rescaleMembershipChanged) CmiRescaleGatherTopology();
  if (Cmi_mynode == 0)
    CmiPrintf("Reconverse> Rescale %d: continuing with %d %s, %d %s\n",
              _Cmi_rescalePass, Cmi_numnodes,
              Cmi_numnodes == 1 ? "process" : "processes", Cmi_npes,
              Cmi_npes == 1 ? "PE" : "PEs");
  // one PE per process: rank 0 is this thread
  converseResumePe(0);
}
#endif

// CMI STATE
CmiState *CmiGetState(void) { return &Cmi_state; };

void CmiInitState(int rank) {
  // allocate state
  Cmi_state.pe = Cmi_nodestart + rank;
  Cmi_state.rank = rank;
  Cmi_state.node = Cmi_mynode;

  Cmi_myrank = rank;

  // initialize idle state
  CmiSetIdle(false);
  CmiSetIdleTime(0.0);

  // allocate global entries
#ifdef ATOMIC_QUEUE_ENABLED
  ConverseQueue<void *> *queue = new ConverseQueue<void *>(thread_queue_per_producer);
  ConverseQueue<void *> *urgentQueue = new ConverseQueue<void *>(thread_queue_per_producer);
#else
  ConverseQueue<void *> *queue = new ConverseQueue<void *>();
  ConverseQueue<void *> *urgentQueue = new ConverseQueue<void *>();
#endif
  std::vector<CmiHandlerInfo> *handlerTable = new std::vector<CmiHandlerInfo>();

  Cmi_queues[Cmi_myrank] = queue;
  Cmi_urgentQueues[Cmi_myrank] = urgentQueue;
  CmiHandlerTable[Cmi_myrank] = handlerTable;
#if CMK_SHRINK_EXPAND
  Cmi_handlerRegisteredFn[Cmi_myrank] = new std::vector<void *>();
#endif

  // random
  CrnInit();
  CpvInitialize(std::vector<NcpyOperationInfo *>,
                newZCPupGets); // Check if this is necessary
  CpvInitialize(int, interopExitFlag);
  CpvAccess(interopExitFlag) = 0;
  if(rank == 0) CmiMemoryIs_flag |= CMI_MEMORY_IS_OS;
  CsvInitialize(CmiIpcManager*, coreIpcManager_);
  CsvAccess(coreIpcManager_) = nullptr;
  CmiOnesidedDirectInit();
  CmiPersistentInit();
  CcdModuleInit();
  CpvInitialize(Queue, CsdSchedQueue);
  CpvAccess(CsdSchedQueue) = (Queue)malloc(sizeof(QueueImpl));
  QueueInit(CpvAccess(CsdSchedQueue));
  CsvInitialize(Queue, CsdNodeQueue);
  CsvInitialize(CsdNodeQueueLen_t, CsdNodeQueueLen);
  if (CmiMyRank() == 0) {
    CsvAccess(CsdNodeQueueLock) = CmiCreateLock();
    CsvAccess(CsdNodeQueue) = (Queue)malloc(sizeof(QueueImpl));
    QueueInit(CsvAccess(CsdNodeQueue));
    CsvAccess(CsdNodeQueueLen).v.store(0, std::memory_order_relaxed);
  }
  CmiNodeBarrier();
}

ConverseQueue<void *> *CmiGetQueue(int rank) { return Cmi_queues[rank]; }
ConverseQueue<void *> *CmiGetUrgentQueue(int rank) { return Cmi_urgentQueues[rank]; }

int CmiThreadQueueSegmentCounts(int urgent, long *allocated, long *recycled) {
  *allocated = *recycled = 0;
#ifdef ATOMIC_QUEUE_ENABLED
  // 0 on a thread that is not a PE, before CmiInitState and after teardown
  if (thread_queue_per_producer || Cmi_queues == nullptr || Cmi_myrank < 0) return 0;
  ConverseQueue<void *> *q = urgent ? CmiGetUrgentQueue(Cmi_myrank) : CmiGetQueue(Cmi_myrank);
  *allocated = (long)q->segments();
  *recycled = (long)q->recycledSegments();
  return 1;
#else
  (void)urgent;
  return 0;
#endif
}

int CmiMyRank() { return CmiGetState()->rank; }

int CmiMyPe() { return CmiGetState()->pe; }

int CmiStopFlag() { return CmiGetState()->stopFlag; }

int CmiMyNode() { return CmiGetState()->node; }

int CmiMyNodeSize() { return Cmi_mynodesize; }

int CmiNumNodes() { return Cmi_numnodes; }

int CmiNumPes() { return Cmi_npes; }

int CmiNodeOf(int pe) { return pe / Cmi_mynodesize; }

int CmiRankOf(int pe) { return pe % Cmi_mynodesize; }

int CmiNodeFirst(int node) { return node * Cmi_mynodesize; }

std::vector<CmiHandlerInfo> *CmiGetHandlerTable() {
  return CmiHandlerTable[CmiMyRank()];
}

CmiHandler CmiHandlerToFunction(int handlerId) {
  return CmiGetHandlerTable()->at(handlerId).hdlr;
}

// The seed balancer's info function index. This used to live in
// collectiveMetaInfo, which the spanning tree broadcast overwrites with the
// broadcast root, so every CldEnqueue(CLD_BROADCAST*) arrived asking for info
// function 0 and called whatever handler happened to be registered first.
int CmiGetInfo(void *msg) {
  CmiMessageHeader *header = static_cast<CmiMessageHeader *>(msg);
  return header->cldInfoFn;
}

void CmiSetInfo(void *msg, int infofn) {
  CmiMessageHeader *header = static_cast<CmiMessageHeader *>(msg);
  // cldInfoFn is CmiInt2, so an info function's index is bounded the same way a
  // handler index already is by CmiSetHandler/CmiSetXHandler. The old
  // collectiveMetaInfo slot was wider, so assert rather than silently truncate.
  CmiAssert(infofn >= 0 && infofn <= 32767);
  header->cldInfoFn = static_cast<CmiInt2>(infofn);
}

void CmiNumberHandler(int n, CmiHandler h) {
  CmiHandlerInfo newEntry;
  newEntry.hdlr = h;
  newEntry.userPtr = nullptr;
#if CMK_SHRINK_EXPAND
  CmiCheckNumberedHandler(n);
#endif
  if (n >= CmiGetHandlerTable()->size()) {
    CmiGetHandlerTable()->resize(n + 1);
  }
  CmiGetHandlerTable()->at(n) = newEntry;
}

void CmiNumberHandlerEx(int n, CmiHandlerEx h, void *userPtr) {
  CmiHandlerInfo newEntry;
  newEntry.exhdlr = h;
  newEntry.userPtr = userPtr;
#if CMK_SHRINK_EXPAND
  CmiCheckNumberedHandler(n);
#endif
  if (n >= CmiGetHandlerTable()->size()) {
    CmiGetHandlerTable()->resize(n + 1);
  }
  CmiGetHandlerTable()->at(n) = newEntry;
}

void CmiPushPEUrgent(int destRank, void *msg) {
  CmiAssertMsg(destRank >= 0 && destRank < Cmi_mynodesize,
               "CmiPushPEUrgent: rank %d out of range", destRank);
  Cmi_urgentQueues[destRank]->push(msg);
}

void CmiSyncSendAndFreeUrgent(int destPE, int messageSize, void *msg) {
  ((CmiMessageHeader *)msg)->urgent = 1;
  CmiSyncSendAndFree(destPE, messageSize, msg);
}

void CmiPushPE(int destRank, int messageSize, void *msg) {
  int rank = destRank;
  CmiAssertMsg(
      rank >= 0 && rank < Cmi_mynodesize,
      "CmiPushPE(myPe: %d, destPe: %d, nodeSize: %d): rank out of range",
      CmiMyPe(), destRank, Cmi_mynodesize);
  // an urgent message (CmiSyncSendAndFreeUrgent) goes to the destination's
  // urgent queue whichever way it arrived: local push, IPC block, or network
  if (((CmiMessageHeader *)msg)->urgent) {
    Cmi_urgentQueues[rank]->push(msg);
    return;
  }
  Cmi_queues[rank]->push(msg);
}

/* Classic Converse scheduler-enqueue API: a message the calling PE wants
 * scheduled on itself goes into its own priority queue (CsdSchedQueue, at
 * priority 0), at the back or at the front. The queue belongs to this PE and
 * is unlocked, so only the owning PE may call these. Users: a CmiSyncSend to
 * one's own PE, CthAwaken's thread tokens, and Charm++'s record-replay engine
 * (ck.C), for which CsdEnqueueLifo means "process this next". A self-sent
 * message is thus scheduled like a Charm++ local message: behind the node
 * queue and the messages from other PEs and the network. */
void CsdEnqueue(void *msg) { QueuePush(CpvAccess(CsdSchedQueue), msg, 0); }
void CsdEnqueueLifo(void *msg) { QueuePushFront(CpvAccess(CsdSchedQueue), msg, 0); }

/* Classic Converse filesystem utility, used by Charm++'s checkpoint code. */
#ifdef _WIN32
extern "C" void CmiMkdir(const char *dirName) { _mkdir(dirName); }
#else
extern "C" void CmiMkdir(const char *dirName) { mkdir(dirName, 0777); }
#endif

void CmiPushPE(int destRank, void *msg) {
  CmiMessageHeader *header = static_cast<CmiMessageHeader *>(msg);
  int messageSize = header->messageSize;
  CmiPushPE(destRank, messageSize, msg);
}

void CmiPushNode(void *msg) {
  CmiNodeQueue->push(msg);
}

#if CMI_MSG_FREE_CHECKS
// Duplicate-free checks; see doc/internals/message-free-checks.md.
namespace {
const int kFreedFrames = 24;
// Larger blocks go back to the allocator at once.
const int kFreedMaxBlock = 65536;
struct FreedStack {
  void *frames[kFreedFrames];
  int n;
};
// This thread's freed blocks not yet returned to the allocator, oldest at
// head. stacks parallels blocks when +msg_free_history records stacks.
struct FreedRing {
  void **blocks;
  FreedStack *stacks;
  int head;
  int count;
  bool off; // drained at teardown: later frees go to the allocator at once
};
thread_local FreedRing t_freed = {nullptr, nullptr, 0, 0, false};
int g_freedCapacity = 64;
bool g_freedStacks = false;

void freedRingPop(FreedRing &r) {
  void *blk = r.blocks[r.head];
  r.head = (r.head + 1) % g_freedCapacity;
  r.count--;
  comm_backend::free(blk);
}

// Takes a marked ordinary block; when the ring is full, returns the oldest
// to the allocator.
void freedRingPush(void *blk) {
  FreedRing &r = t_freed;
  if (r.off || SIZEFIELD(blk) > kFreedMaxBlock) {
    comm_backend::free(blk);
    return;
  }
  if (r.blocks == nullptr) {
    r.blocks = (void **)calloc(g_freedCapacity, sizeof(void *));
    if (g_freedStacks)
      r.stacks = (FreedStack *)calloc(g_freedCapacity, sizeof(FreedStack));
    if (r.blocks == nullptr || (g_freedStacks && r.stacks == nullptr))
      CmiAbort("CmiFree: out of memory for the freed-message ring\n");
  }
  if (r.count == g_freedCapacity) freedRingPop(r);
  int slot = (r.head + r.count) % g_freedCapacity;
  r.blocks[slot] = blk;
  if (r.stacks)
    r.stacks[slot].n = CmiCaptureStack(r.stacks[slot].frames, kFreedFrames, 0);
  r.count++;
}
} // namespace

// Says "on this PE" only when blk is in this thread's ring; see "Which PE
// reports" in doc/internals/message-free-checks.md.
void CmiFreedAbort(void *blk, void *msg, const char *what) {
  FreedRing &r = t_freed;
  int found = -1;
  for (int i = 0; i < r.count && found < 0; i++) {
    int slot = (r.head + i) % g_freedCapacity;
    if (r.blocks[slot] == blk) found = slot;
  }
  if (found >= 0 && r.stacks) {
    fprintf(stderr, "[%d] The message %p was freed earlier on this PE at:\n",
            CmiMyPe(), msg);
    CmiPrintStack(r.stacks[found].frames, r.stacks[found].n);
  } else if (found >= 0) {
    fprintf(stderr, "[%d] Run with +msg_free_history <N> to see the stack of "
            "the first free.\n", CmiMyPe());
  } else {
    fprintf(stderr, "[%d] This PE does not hold the block: the extra free "
            "may have been on another PE, and with several references this "
            "PE may be a legal holder.\n", CmiMyPe());
  }
  CmiAbort("%s %p (freed earlier%s)\n", what, msg,
           found >= 0 ? " on this PE" : "");
}

// Returns this thread's held blocks to the allocator; later frees go to it
// at once.
static void CmiFreedRingDrain() {
  FreedRing &r = t_freed;
  while (r.count > 0) freedRingPop(r);
  free(r.blocks);
  free(r.stacks);
  r.blocks = nullptr;
  r.stacks = nullptr;
  r.off = true;
}

static void CmiFreedRingInitArgs(char **argv) {
  int n = 0;
  if (CmiGetArgIntDesc(argv, "+msg_free_history", &n,
                       "error-checking builds: hold the last N freed messages "
                       "per PE and record where each was freed")) {
    if (n < 1 || n > 65536)
      CmiAbort("+msg_free_history %d: give a count from 1 to 65536\n", n);
    g_freedCapacity = n;
    g_freedStacks = true;
  }
}
#endif

void *CmiAlloc(int size) {
  if (size <= 0) {
    CmiPrintf("CmiAlloc: size <= 0\n");
    return nullptr;
  }
  //CmiPrintf("CmiAlloc: Allocating size = %d\n", size);
  char* ptr = (char*)comm_backend::malloc(size);

  if (size >= CmiMsgHeaderSizeBytes) {
    // Set zcMsgType in the converse message header to CMK_REG_NO_ZC_MSG
    CMI_ZC_MSGTYPE((void *)ptr) = CMK_REG_NO_ZC_MSG;
    CmiSetMsgNokeep((void *)ptr, 0);
    // CmiPushPE reads the mark on every message it routes, including ones
    // pushed without a send call: a new message starts unmarked.
    ((CmiMessageHeader *)ptr)->urgent = 0;
  }

  REFFIELDSET(ptr, 1);
  SIZEFIELD(ptr) = size;
  return ptr;
}

// header ref count methods

// TODO: what is this for? still needed? copied from old converse.
static void *CmiAllocFindEnclosing(void *blk) {
  int refCount = REFFIELD(blk);
  while (refCount < 0) {
    blk = (void *)((char *)blk + refCount); /* Jump to enclosing block */
    refCount = REFFIELD(blk);
  }
  return blk;
}

void CmiFree(void *msg) {
  if (msg == nullptr) {
    CmiPrintf("CmiFree: msg is nullptr\n");
    return;
  }
  void *parentBlk = CmiAllocFindEnclosing(msg);
  int refCount = REFFIELDDEC(parentBlk);
#if CMI_MSG_FREE_CHECKS
  // The enclosing block's count is never 0 or negative before a legal
  // decrement: 0 is a second free racing the first on another PE.
  if (refCount == CMI_FREED_REFCOUNT || refCount <= 0)
    CmiFreedAbort(parentBlk, msg, "CmiFree: duplicate free of a message");
  // an idle persistent receive buffer holds exactly the base
  if (refCount == CMK_PERSISTENT_REFBASE)
    CmiFreedAbort(parentBlk, msg,
               "CmiFree: duplicate free of a persistent receive buffer");
#endif

  // Persistent receive buffers carry a reference count biased above
  // CMK_PERSISTENT_REFBASE. They belong to their channel, not to the
  // allocator, so releasing the last reference hands the buffer back to its
  // sender instead of freeing memory.
  if (refCount > CMK_PERSISTENT_REFBASE) {
    if (refCount == CMK_PERSISTENT_REFBASE + 1)
      CmiPersistentReleaseBuffer(parentBlk);
    return;
  }

  if (refCount == 1) {
#if CMI_MSG_FREE_CHECKS
    // before the IPC pool can hand the block out again
    REFFIELDSET(parentBlk, CMI_FREED_REFCOUNT);
#endif
    // we should only free _our_ IPC blocks -- so calling CmiFree on
    // an IPC block issued by another process will cause a bad free!
    // (note -- this would only occur if you alloc an ipc block then
    //          decide not to send it; that should be avoided! )
    // NOTE: this must only happen once the last reference drops --
    // recycling the block into the shared free list while other
    // references remain lets two senders allocate the same block.
    CmiIpcBlock* ipc;
    auto* manager = CsvAccess(coreIpcManager_);
    // Ask about the enclosing block, not about msg: a message nested inside
    // a pool message carries a negative reference count, and BLKSTART(msg)
    // would point into the middle of the block -- CmiIsIpcBlock only range
    // checks, so it would hand back a bogus block to push onto a free list.
    if (manager && parentBlk &&
        (ipc = CmiIsIpcBlock(manager, BLKSTART(parentBlk), CmiMyNode()))) {
      CmiFreeIpcBlock(manager, ipc);
      return;
    }

#if CMI_MSG_FREE_CHECKS
    freedRingPush(parentBlk);
#else
    comm_backend::free(parentBlk);
#endif
  }
}

int CmiGetReference(void *blk) { return REFFIELD(CmiAllocFindEnclosing(blk)); }

void CmiReference(void *blk) {
  void *parentBlk = CmiAllocFindEnclosing(blk);
  CMI_CHECK_NOT_FREED(parentBlk, "CmiReference: a reference to a freed message");
  REFFIELDINC(parentBlk);
}

int CmiSize(void *blk) { return SIZEFIELD(blk); }

void CmiMemoryMarkBlock(void *blk) {}

void CmiSyncSend(int destPE, int messageSize, void *msg) {
  char *copymsg = (char *)CmiAlloc(messageSize);
  std::memcpy(copymsg, msg,
              messageSize); // optionally avoid memcpy and block instead
  CmiSyncSendAndFree(destPE, messageSize, copymsg);
}

void CmiSyncSendAndFree(int destPE, int messageSize, void *msg) {
  // A handle array installed by CmiUsePersistentHandle() routes this send
  // through a persistent channel, unless the channel cannot carry it.
  if (CpvAccess(phs) != nullptr &&
      CmiPersistentHandleSend(destPE, messageSize, msg))
    return;
  CmiSyncSendAndFreeNoPersistent(destPE, messageSize, msg);
}

void CmiSyncSendAndFreeNoPersistent(int destPE, int messageSize, void *msg) {
  CMI_CHECK_NOT_FREED(msg, "CmiSyncSendAndFree: sending a freed message");
  CmiMessageHeader *header = static_cast<CmiMessageHeader *>(msg);

  header->destPE = destPE;
  int destNode = CmiNodeOf(destPE);

  if (destNode >= Cmi_numnodes || destNode < 0) {
    CmiAbort("Destnode %d out of range %d\n", destPE, Cmi_numnodes);
  }

  if (CmiMyNode() == destNode) {
    // a self-send goes straight to this PE's priority queue, except an urgent
    // one, which CmiPushPE routes to the urgent queue like every other arrival
    if (CmiRankOf(destPE) == Cmi_myrank && !header->urgent) CsdEnqueue(msg);
    else CmiPushPE(CmiRankOf(destPE), messageSize, msg);
  } else if (!CmiIpcTrySendAndFree(destNode, CmiRankOf(destPE), messageSize,
                                   msg)) {
    // Not a peer process on this host, or too big for the pool: over the
    // network it goes.
    CMI_COUNT_AM_SENT();
    comm_backend::issueAm(CmiNodeToGlobal(destNode), msg, messageSize,
                          MRFIELD(msg), CommLocalHandler, g_amHandler,
                          nullptr); // Commlocalhandler will free msg
  }
}

void CmiInterSyncSend(int destPE, int partition, int messageSize, void *msg) {
  char *copymsg = (char *)CmiAlloc(messageSize);
  std::memcpy(copymsg, msg, messageSize);
  CmiInterSyncSendAndFree(destPE, partition, messageSize, copymsg);
}

void CmiInterSyncSendAndFree(int destPE, int partition, int messageSize,
                             void *msg) {
  CMI_CHECK_NOT_FREED(msg, "CmiInterSyncSendAndFree: sending a freed message");
  CmiMessageHeader *header = static_cast<CmiMessageHeader *>(msg);
  header->destPE = destPE;
  // check partition num
  if (partition < 0 || partition >= CmiNumPartitions()) {
    CmiAbort("CmiInterSyncSend: partition %d out of range\n", partition);
  }
  // check if this is my partition, if so sync send
  if (CmiMyPartition() == partition) {
    CmiSyncSendAndFree(destPE, messageSize, msg);
    return;
  }
  // not my partition, use comm backend
  // translate destPE to global
  int globalDestPE = CmiGetPeGlobal(destPE, partition);
  header->destPE = globalDestPE;
  /* pe_lToGTranslate already returned a global PE, so its node is global too.
     Running it through node_lToGTranslate again would add the destination
     partition's node prefix a second time. */
  int destNode = CmiNodeOf(globalDestPE);
  CMI_COUNT_AM_SENT();
  comm_backend::issueAm(destNode, msg, messageSize, MRFIELD(msg),
                        CommLocalHandler, g_amHandler, nullptr);
}

void CmiInterSyncSendFn(int destPE, int partition, int messageSize, char *msg) {
  CmiInterSyncSend(destPE, partition, messageSize, (void *)msg);
}

void CmiInterFreeSendFn(int destPE, int partition, int messageSize, char *msg) {
  CmiInterSyncSendAndFree(destPE, partition, messageSize, (void *)msg);
}

// EXIT TOOLS

// The status travels in the payload, not in the header's collectiveMetaInfo:
// that field belongs to whichever collective is carrying the message, and the
// broadcast below overwrites it with the spanning tree root.
struct CmiExitMsg {
  CmiMessageHeader header;
  int status;
};

void CmiExitHelper(int status) {
  CmiExitMsg *exitMsg = (CmiExitMsg *)CmiAlloc(sizeof(CmiExitMsg));
  exitMsg->header.handlerId = Cmi_exitHandler;
  exitMsg->status = status;
  CmiSyncBroadcastAllAndFree(sizeof(*exitMsg), exitMsg);
}

void CmiExit(int status) // note: status isn't being used meaningfully
{
  CmiExitHelper(status);
}

// HANDLER TOOLS

// Adds entry to this PE's handler table and returns its index. fn is the
// handler function.
static int CmiRegisterHandlerEntry(const CmiHandlerInfo &entry, void *fn) {
  std::vector<CmiHandlerInfo> *handlerVector = CmiGetHandlerTable();
#if CMK_SHRINK_EXPAND
  const int rank = CmiMyRank();
  std::vector<void *> &registeredFn = *Cmi_handlerRegisteredFn[rank];
  int &next = Cmi_handlerReplayNext[rank];
  if (next >= 0) {
    // Survivor pass: the registration takes the next index of the replay. It
    // aborts if the first pass registered a different function there.
    const int idx = next++;
    if (idx < Cmi_handlerStartupCount[rank]) {
      void *was = idx < (int)registeredFn.size() ? registeredFn[idx] : nullptr;
      if (was != fn)
        CmiAbort("CmiRegisterHandler: on survivor pass %d after a rescale, "
                 "registration %d of the start function (handler index %d) "
                 "is of a different function (%p) than on the first pass "
                 "(%p). Every layer must repeat its handler registrations in "
                 "the order of the first pass, so that the indices match "
                 "those of a process that starts now.\n",
                 _Cmi_rescalePass, idx - Cmi_handlerStartBase[rank] + 1, idx,
                 fn, was);
      (*handlerVector)[idx] = entry;
      return idx;
    }
    // past the first pass's start-function registrations: appended
  }
  handlerVector->push_back(entry);
  registeredFn.resize(handlerVector->size(), nullptr);
  registeredFn.back() = fn;
#else
  (void)fn;
  handlerVector->push_back(entry);
#endif
  return handlerVector->size() - 1;
}

int CmiRegisterHandler(CmiHandler h) {
  CmiHandlerInfo newEntry;
  newEntry.hdlr = h;
  newEntry.userPtr = nullptr;
  return CmiRegisterHandlerEntry(newEntry, (void *)h);
}

int CmiRegisterHandlerEx(CmiHandlerEx h, void *userPtr) {
  CmiHandlerInfo newEntry;
  newEntry.exhdlr = h;
  newEntry.userPtr = userPtr;
  return CmiRegisterHandlerEntry(newEntry, (void *)h);
}

#if CMK_SHRINK_EXPAND
// In a rescalable run, aborts unless n is an index that CmiRegisterHandler
// returned.
void CmiCheckNumberedHandler(int n) {
  if (_Cmi_rescalable && n >= (int)CmiGetHandlerTable()->size())
    CmiAbort("CmiNumberHandler(%d): in a rescalable run, CmiNumberHandler "
             "may only repoint an index that CmiRegisterHandler returned "
             "(this PE has %d)\n",
             n, (int)CmiGetHandlerTable()->size());
}

// Called when the start function returns, in a rescalable run. The first pass
// records the handler count. A survivor pass ends the replay, and aborts if
// it registered fewer handlers than the first pass.
void CmiHandlerCheckStartupReplay(void) {
  const int rank = CmiMyRank();
  const int now = (int)CmiGetHandlerTable()->size();
  if (_Cmi_rescalePass == 0 || Cmi_handlerReplayNext[rank] < 0) {
    Cmi_handlerStartupCount[rank] = now;
    return;
  }
  const int replayed = Cmi_handlerReplayNext[rank];
  Cmi_handlerReplayNext[rank] = -1;
  // the counts printed are of the start function's registrations
  const int base = Cmi_handlerStartBase[rank];
  if (replayed < Cmi_handlerStartupCount[rank])
    CmiAbort("CmiRegisterHandler: on survivor pass %d after a rescale, PE %d "
             "registered %d handlers by the end of its start function, and "
             "%d on the first pass. Every layer must repeat its handler "
             "registrations on a survivor pass.\n",
             _Cmi_rescalePass, CmiMyPe(), replayed - base,
             Cmi_handlerStartupCount[rank] - base);
}

void CmiRescaleKeepHandlers(int n) {
  const int rank = CmiMyRank();
  int &next = Cmi_handlerReplayNext[rank];
  if (next < 0)
    CmiAbort("CmiRescaleKeepHandlers: PE %d is not in the start function of "
             "a survivor pass (pass %d)\n",
             CmiMyPe(), _Cmi_rescalePass);
  // the first pass's registrations not yet repeated or kept: none once the
  // start function has registered past the first pass's count
  int left = Cmi_handlerStartupCount[rank] - next;
  if (left < 0) left = 0;
  if (n < 0) n = left;
  if (n > left)
    CmiAbort("CmiRescaleKeepHandlers(%d): on survivor pass %d, PE %d has "
             "%d registrations of the first pass's start function left\n",
             n, _Cmi_rescalePass, CmiMyPe(), left);
  next += n;
}

int CmiRescaleStartupHandlerCount(void) {
  if (!_Cmi_rescalable) return 0;
  const int rank = CmiMyRank();
  const int base = Cmi_handlerStartBase[rank];
  // a survivor pass's start function
  if (Cmi_handlerReplayNext[rank] >= 0)
    return Cmi_handlerReplayNext[rank] - base;
  // the first pass's start function
  if (!_Cmi_startFnReturned) return (int)CmiGetHandlerTable()->size() - base;
  return Cmi_handlerStartupCount[rank] - base;
}

int CmiRescaleLateHandlerCount(void) {
  const int rank = CmiMyRank();
  // in the first pass's start function: every registration so far is its own
  if (!_Cmi_startFnReturned && Cmi_handlerReplayNext[rank] < 0) return 0;
  return (int)CmiGetHandlerTable()->size() - Cmi_handlerStartupCount[rank];
}
#endif

//decrement to enqueue

DecrementToEnqueueMsg *CmiCreateDecrementToEnqueue(void *msg, unsigned int initialCount){
  if(initialCount == 0){
    CmiAbort("CmiCreateDecrementToEnqueue: initialCount cannot be zero\n");
  }
  DecrementToEnqueueMsg *dteMsg = static_cast<DecrementToEnqueueMsg *>(malloc(sizeof(DecrementToEnqueueMsg)));
  dteMsg->counter = static_cast<unsigned int *>(malloc(sizeof(unsigned int)));
  *(dteMsg->counter) = initialCount;
  dteMsg->msg = msg;
  return dteMsg;
}

void CmiDecrementCounter(DecrementToEnqueueMsg *dteMsg){
  if(dteMsg == nullptr){
    CmiAbort("CmiDecrementCounter: dteMsg is nullptr\n");
  }
  if(dteMsg->counter == nullptr){
    // In concurrent scenarios the counter pointer may have been freed by
    // another thread (race between decrements). Instead of aborting, be
    // tolerant and return silently since the counter has already been
    // consumed.
    return;
  }
#if CMI_MSVC
  unsigned int oldValue = (unsigned int)_InterlockedExchangeAdd(
      (volatile long *)dteMsg->counter, -1);
#else
  unsigned int oldValue = __atomic_fetch_sub(dteMsg->counter, 1, __ATOMIC_SEQ_CST);
#endif
  if(oldValue == 0){
    CmiAbort("CmiDecrementCounter: counter already zero, cannot decrement further\n");
  }
  if(oldValue == 1){
    //get dest PE from message header
    CmiMessageHeader *header = static_cast<CmiMessageHeader *>(dteMsg->msg);
    int destPE = header->destPE;
    CmiAssertMsg(
      destPE >= 0 && destPE < Cmi_npes,
      "CmiDecrementCounter: destPE out of range"
    );
    // enqueue the message without freeing
    CmiSyncSend(destPE, header->messageSize, dteMsg->msg);
  }
}

void CmiResetCounter(DecrementToEnqueueMsg *dteMsg, unsigned int newCount){
  if(dteMsg == nullptr){
    CmiAbort("CmiResetCounter: dteMsg is nullptr\n");
  }
  if(dteMsg->counter == nullptr){
    CmiAbort("CmiResetCounter: counter is nullptr\n");
  }
  if(newCount == 0){
    CmiAbort("CmiResetCounter: newCount cannot be zero\n");
  }
#if CMI_MSVC
  _InterlockedExchange((volatile long *)dteMsg->counter, (long)newCount);
#else
  __atomic_store_n(dteMsg->counter, newCount, __ATOMIC_SEQ_CST);
#endif
}

void CmiFreeDecrementToEnqueue(DecrementToEnqueueMsg *dteMsg){
  if(dteMsg == nullptr){
    CmiAbort("CmiFreeDecrementToEnqueue: dteMsg is nullptr\n");
  }
  if(dteMsg->counter == nullptr){
    CmiAbort("CmiFreeDecrementToEnqueue: counter is nullptr\n");
  }
  free(dteMsg->counter);
  free(dteMsg);
}

void CmiBarrier(void) {
  CmiNodeBarrier();
  if (CmiMyRank() == 0) {
    comm_backend::barrier();
  }
  CmiNodeBarrier();
}

void CmiNodeBarrier(void) {
  static Barrier nodeBarrier(CmiMyNodeSize());
  int64_t ticket = nodeBarrier.arrive();
  while (!nodeBarrier.test_ticket(ticket)) {
    comm_backend::progress();
  }
}

// TODO: in the original converse, this variant blocks comm thread as well.
// CmiNodeBarrier does not.
void CmiNodeAllBarrier() { CmiNodeBarrier(); }

void CmiAssignOnce(int *variable, int value) {
  if (CmiMyRank() == 0) {
    *variable = value;
  }
  CmiNodeAllBarrier();
}

// status default is 0
void CsdExitScheduler() { CmiGetState()->stopFlag = 1; }

static void runAbortFlush();

void CmiExitHandler(void *msg) {
  int status = static_cast<CmiExitMsg *>(msg)->status;
#if CMK_SHRINK_EXPAND
  if (status != 1 && CmiRescalePending())
    CmiAbort("CmiExit: the exit message arrived while a rescale is pending on "
             "this process. One PE must sequence exit and rescale: no exit "
             "until the survivor pass has run, or withdraw the request "
             "first.\n");
  _Cmi_exitStarted.store(true, std::memory_order_relaxed);
#endif

  // CmiExit(1): every PE aborts.
  if (status == 1) {
    runAbortFlush();
    std::signal(SIGABRT, SIG_DFL);
    abort();
  }

  CsdExitScheduler();
}

ConverseNodeQueue<void *> *CmiGetNodeQueue() { return CmiNodeQueue; }

void CmiSyncNodeSend(unsigned int destNode, unsigned int size, void *msg) {
  char *copymsg = (char *)CmiAlloc(size);
  std::memcpy(copymsg, msg, size); // optionally avoid memcpy and block instead
  CmiSyncNodeSendAndFree(destNode, size, copymsg);
}

void CmiSyncNodeSendAndFree(unsigned int destNode, unsigned int size,
                            void *msg) {
  CMI_CHECK_NOT_FREED(msg, "CmiSyncNodeSendAndFree: sending a freed message");
  CmiMessageHeader *header = static_cast<CmiMessageHeader *>(msg);

  header->destPE = CmiMessageDestPENode;

  if (destNode >= Cmi_numnodes || destNode < 0) {
    CmiAbort("Destnode %d out of range %d\n", destNode, Cmi_numnodes);
  }

  if (CmiMyNode() == destNode) {
    CmiNodeQueue->push(msg);
  } else if (!CmiIpcTrySendAndFree(destNode, cmi::ipc::nodeDatagram, size,
                                   msg)) {
    CMI_COUNT_AM_SENT();
    comm_backend::issueAm(CmiNodeToGlobal(destNode), msg, size, MRFIELD(msg),
                          CommLocalHandler, g_amHandler, nullptr);
  }
}

void CmiInterSyncNodeSend(int destNode, int partition, int messageSize,
                          void *msg) {
  char *copymsg = (char *)CmiAlloc(messageSize);
  std::memcpy(copymsg, msg, messageSize);
  CmiInterSyncNodeSendAndFree(destNode, partition, messageSize, copymsg);
}

void CmiInterSyncNodeSendAndFree(int destNode, int partition, int messageSize,
                                 void *msg) {
  CMI_CHECK_NOT_FREED(msg, "CmiInterSyncNodeSendAndFree: sending a freed message");
  CmiMessageHeader *header = static_cast<CmiMessageHeader *>(msg);

  if (partition < 0 || partition >= CmiNumPartitions()) {
    CmiAbort("CmiInterSyncSend: partition %d out of range\n", partition);
  }
  if (CmiMyPartition() == partition) {
    CmiSyncNodeSendAndFree(destNode, messageSize, msg);
    return;
  }
  // not my partition, use comm backend
  int globalDestNode = CmiGetNodeGlobal(destNode, partition);
  header->destPE = CmiMessageDestPENode;
  CMI_COUNT_AM_SENT();
  comm_backend::issueAm(globalDestNode, msg, messageSize, MRFIELD(msg),
                        CommLocalHandler, g_amHandler, nullptr);
}

void CmiInterSyncNodeSendFn(int destNode, int partition, int messageSize,
                            char *msg) {
  CmiInterSyncNodeSend(destNode, partition, messageSize, msg);
}

void CmiInterSyncNodeSendAndFreeFn(int destNode, int partition, int messageSize,
                                   char *msg) {
  CmiInterSyncNodeSendAndFree(destNode, partition, messageSize, msg);
}

// fn versions of the above
void CmiSyncSendFn(int destPE, int messageSize, char *msg) {
  CmiSyncSend(destPE, messageSize, (void *)msg);
}

void CmiFreeSendFn(int destPE, int messageSize, char *msg) {
  CmiSyncSendAndFree(destPE, messageSize, (void *)msg);
}

void CmiSyncBroadcastFn(int size, char *msg) {
  CmiSyncBroadcast(size, (void *)msg);
}

void CmiSyncBroadcastAllFn(int size, char *msg) {
  CmiSyncBroadcastAll(size, (void *)msg);
}

void CmiFreeBroadcastFn(int size, char *msg) {
  CmiSyncBroadcastAndFree(size, (void *)msg);
}

void CmiFreeNodeSendFn(int destNode, int size, char *msg) {
  CmiSyncNodeSendAndFree(destNode, size, (void *)msg);
}

void CmiFreeBroadcastAllFn(int size, char *msg) {
  CmiSyncBroadcastAllAndFree(size, (void *)msg);
}

int CmiGetPageSize(void) {
#ifdef _WIN32
  SYSTEM_INFO system_info;
  GetSystemInfo(&system_info);
  return (int)system_info.dwPageSize;
#else
  static int cached = 0;
  if (cached == 0) {
    long ps = sysconf(_SC_PAGESIZE);
    cached = (ps > 0) ? (int)ps : 4096;
  }
  return cached;
#endif
}

void CmiInitMsgHeader(void *msg, int size) {
  if (size < (int)CmiMsgHeaderSizeBytes) return;
  CmiMessageHeader *header = static_cast<CmiMessageHeader *>(msg);
  header->messageSize = size;
  header->zcMsgType = CMK_REG_NO_ZC_MSG;
  CmiSetMsgNokeep(msg, 0);
}

void CmiSetHandler(void *msg, int handlerId) {
  CmiMessageHeader *header = (CmiMessageHeader *)msg;
  header->handlerId = handlerId;
}

CLINKAGE void CmiSetMsgNokeep(void *msg, int nokeep) {
  ((CmiMessageHeader *)msg)->nokeep = (nokeep != 0);
}

CLINKAGE int CmiMsgIsNokeep(const void *msg) {
  return ((const CmiMessageHeader *)msg)->nokeep ? 1 : 0;
}

void CmiSetXHandler(void *msg, int xhandlerId) {
  CmiMessageHeader *header = (CmiMessageHeader *)msg;
  header->swapHandlerId = xhandlerId;
}

int CmiGetHandler(void *msg) {
  CmiMessageHeader *header = (CmiMessageHeader *)msg;
  int handlerId = header->handlerId;
  return handlerId;
}

int CmiGetXHandler(void *msg) {
  CmiMessageHeader *header = (CmiMessageHeader *)msg;
  int xhandlerId = header->swapHandlerId;
  return xhandlerId;
}

CmiHandler CmiGetHandlerFunction(void *msg) {
  int handlerId = CmiGetHandler(msg);
  return CmiGetHandlerTable()->at(handlerId).hdlr;
}

void CmiHandleMessage(void *msg) {
  // No CMI_CHECK_NOT_FREED here: the scheduler also hands this buffers that
  // are not from CmiAlloc (thread resume tokens, CkLoop and OpenMP tasks).
  // process event
  CmiMessageHeader *header = (CmiMessageHeader *)msg;
  int handler = header->handlerId;
  int size = header->messageSize;

  // call handler (takes in pointer to whole message)

  CmiCallHandler(handler, msg);
}

/* Formats into stack (n bytes) or, for a longer message, a malloc'd buffer;
   *out is the one used. Returns the message's length, truncated to n - 1 if
   the heap buffer cannot be allocated, or vsnprintf's negative result. */
static int formatMessage(char *stack, size_t n, char **out, const char *format,
                         va_list args) {
  va_list args2;
  va_copy(args2, args);
  int len = vsnprintf(stack, n, format, args);
  *out = stack;
  if (len < 0) {
    stack[0] = '\0';
  } else if (len >= (int)n) {
    char *heap = (char *)malloc((size_t)len + 1);
    if (heap != NULL) {
      vsnprintf(heap, (size_t)len + 1, format, args2);
      *out = heap;
    } else {
      len = (int)n - 1;
    }
  }
  va_end(args2);
  return len;
}

// Formats, then one fwrite and a flush: one write for a message that fits in
// stdout's buffer (a longer one is split at the buffer size).
int CmiPrintf(const char *format, ...) {
  if (quietMode) return 0;
  char stackmsg[1024];
  char *msg;
  va_list args;
  va_start(args, format);
  int len = formatMessage(stackmsg, sizeof(stackmsg), &msg, format, args);
  va_end(args);
  if (len > 0) fwrite(msg, 1, (size_t)len, stdout);
  fflush(stdout);
  if (msg != stackmsg) free(msg);
  return 0;
}

// Seconds since ConverseInit. The start is subtracted as an integer
// time_point before the conversion to double, so the result keeps the
// clock's full resolution.
double CmiWallTimer() {
  return std::chrono::duration<double>(CmiClock::now() - Cmi_startPoint)
      .count();
}

double CmiStartTimer() { return 0.0; }

double CmiInitTime(void) { return Cmi_startSystemTime; }

int CmiTimerAbsolute() {
  // Reconverse FIXME: The purpose of this function is unclear
  return 0;
}

void CmiAbortHelper(const char *source, const char *message,
                    const char *suggestion, int tellDebugger,
                    int framesToSkip) {
  /* CmiError, as in classic: stderr is never suppressed by ++quiet and is
     flushed before the abort() that follows. */
  CmiError("------- Processor %d Exiting: %s ------\n"
           "Reason: %s\n",
           CmiMyPe(), source, message);
}

/* CmiSetAbortHook (converse.h). Process-wide, so that it holds before
   ConverseInit and on every PE thread. */
static std::atomic<CmiAbortHookFn> abortHook{nullptr};
/* 0: the hook has not run; 1: a thread is inside it; 2: it returned. */
static std::atomic<int> abortHookState{0};

void CmiSetAbortHook(CmiAbortHookFn hook) { abortHook.store(hook); }

/* How long a thread that aborts while another runs the hook waits for it
   before going on to abort() regardless, so that a hook that blocks cannot
   keep the process alive. */
static const int abortHookWaitSeconds = 10;

/* Waits while state is 1 (another thread is running a step that must finish
   before this thread aborts), for at most abortHookWaitSeconds. */
static void waitForAbortStep(const std::atomic<int> &state) {
  const auto deadline = std::chrono::steady_clock::now() +
                        std::chrono::seconds(abortHookWaitSeconds);
  while (state.load() == 1 && std::chrono::steady_clock::now() < deadline)
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
}

#if RECONVERSE_COVERAGE
/* The clang profile runtime (-fprofile-instr-generate). Each image linked
   with it has its own copy, so this writes reconverse's counters only. */
extern "C" int __llvm_profile_write_file(void);
#endif

/* CmiRegisterAbortFlush (converse.h). Process-wide, like the abort hook. */
static const int maxAbortFlushFns = 8;
static std::atomic<CmiAbortFlushFn> abortFlushFns[maxAbortFlushFns];
static std::atomic<int> abortFlushCount{0};
static std::mutex abortFlushRegisterLock;
/* 0: the flush step has not run; 1: a thread is inside it; 2: it is done. */
static std::atomic<int> abortFlushState{0};

void CmiRegisterAbortFlush(CmiAbortFlushFn fn) {
  if (fn == nullptr)
    return;
  bool full = false;
  {
    std::lock_guard<std::mutex> guard(abortFlushRegisterLock);
    int n = abortFlushCount.load();
    for (int i = 0; i < n; i++)
      if (abortFlushFns[i].load() == fn)
        return;
    if (n == maxAbortFlushFns) {
      full = true;
    } else {
      abortFlushFns[n].store(fn);
      abortFlushCount.store(n + 1);
    }
  }
  // Not CmiAbort: this may run before ConverseInit, where CmiMyPe is unset.
  if (full) {
    fprintf(stderr, "CmiRegisterAbortFlush: more than %d functions\n",
            maxAbortFlushFns);
    fflush(stderr);
    std::signal(SIGABRT, SIG_DFL);
    abort();
  }
}

/* Runs the flush step at most once per process: reconverse's own profile
   write in coverage builds, then the registered functions in order. A thread
   that finds another one inside it waits, up to abortHookWaitSeconds, so that
   its abort() does not end the process during a write. A CmiAbort raised
   inside the step skips it. */
static void runAbortFlush() {
  static thread_local bool inFlush = false;
  if (inFlush)
    return;
  int notRun = 0;
  if (abortFlushState.compare_exchange_strong(notRun, 1)) {
    inFlush = true;
#if RECONVERSE_COVERAGE
    __llvm_profile_write_file();
#endif
    int n = abortFlushCount.load();
    for (int i = 0; i < n; i++)
      abortFlushFns[i].load()();
    inFlush = false;
    abortFlushState.store(2);
    return;
  }
  waitForAbortStep(abortFlushState);
}

/* Runs the hook at most once per process. A thread that finds another one
   inside it waits, up to abortHookWaitSeconds: the hook is there to end the
   job (MPI_Abort), and this thread's abort() could kill the process before
   the hook has reached the other processes. A CmiAbort the hook itself
   causes skips it. */
static void runAbortHook(int code, const char *msg) {
  static thread_local bool inHook = false;
  CmiAbortHookFn hook = abortHook.load();
  if (hook == nullptr || inHook)
    return;
  int notRun = 0;
  if (abortHookState.compare_exchange_strong(notRun, 1)) {
    inHook = true;
    hook(code, msg);
    inHook = false;
    abortHookState.store(2);
    return;
  }
  waitForAbortStep(abortHookState);
}

/* Ends the process as CmiAbort does when something calls exit() during an
   abort, before the static destructors run (doc/internals/comm-backend.md,
   "Abort"). */
static void abortAtExit() {
  std::signal(SIGABRT, SIG_DFL);
  abort();
}

/* Registers abortAtExit once per process; another aborting thread waits
   until it is registered. */
static void registerAbortAtExit() {
  static const int registered = std::atexit(abortAtExit);
  (void)registered;
}

void CmiAbort(const char *format, ...) {
  char stackmsg[1024];
  char *newmsg; // not freed: abort() below ends the process
  va_list args;
  va_start(args, format);
  formatMessage(stackmsg, sizeof(stackmsg), &newmsg, format, args);
  va_end(args);
  CmiAbortHelper("Called CmiAbort", newmsg, NULL, 1, 0);
  /* After the reason line, which then prints even if this waits; before
     every step below, any of which may call exit(). */
  registerAbortAtExit();
#if CMK_SHRINK_EXPAND
  /* First, as the steps below can block: other launches of this job. */
  rescale_join::reportAbort(CmiMyPe(), newmsg);
#endif
  CmiPrintStackTrace(1); // skip CmiAbort's own frame

  /* Before the hook, which may end the process (MPI_Abort). */
  runAbortFlush();

  /* No CmiExitHelper(): the program's abort hook ends the other ranks (MPI
     interop), or the process manager does (abortAll), or the launcher does
     when this one dies. The trace is already printed, so SIGABRT goes back to
     its default disposition before abort(). */
  runAbortHook(1, newmsg);
  comm_backend::abortAll(1, newmsg);
  std::signal(SIGABRT, SIG_DFL);
  abort();
}

void CmiAbortWithJob(const char *reason) {
  CmiError("------- Process %d Exiting: another process of the job, of another "
           "launch, has ended ------\nReason: %s\n",
           Cmi_mynode, reason);
  registerAbortAtExit(); // as in CmiAbort
  runAbortFlush();
  comm_backend::abortAll(1, reason);
  std::signal(SIGABRT, SIG_DFL);
  abort();
}

int CmiScanf(const char *format, ...) {
  int ret;
  {
    va_list args;
    va_start(args, format);
    { ret = vscanf(format, args); }
    va_end(args);
  }
  return ret;
}

/* One write per message, so that a launcher relaying merged output cannot
   split it. stderr is always flushed. */
int CmiError(const char *format, ...) {
  char stackmsg[1024];
  char *msg;
  va_list args;
  va_start(args, format);
  int len = formatMessage(stackmsg, sizeof(stackmsg), &msg, format, args);
  va_end(args);
  if (len > 0) fwrite(msg, 1, (size_t)len, stderr);
  fflush(stderr);
  if (msg != stackmsg) free(msg);
  return len;
}

void __CmiEnforceHelper(const char* expr, const char* fileName, const char* lineNum)
{
  CmiAbort("[%d] Assertion \"%s\" failed in file %s line %s.\n", CmiMyPe(), expr,
           fileName, lineNum);
}

void __CmiEnforceMsgHelper(const char* expr, const char* fileName, const char* lineNum,
                           const char* msg, ...)
{
  va_list args;
  va_start(args, msg);

  // Get length of formatted string
  va_list argsCopy;
  va_copy(argsCopy, args);
  const auto size = 1 + vsnprintf(nullptr, 0, msg, argsCopy);
  va_end(argsCopy);

  // Allocate a buffer of right size and create formatted string in it
  std::vector<char> formatted(size);
  vsnprintf(formatted.data(), size, msg, args);
  va_end(args);

  CmiAbort("[%d] Assertion \"%s\" failed in file %s line %s.\n%s", CmiMyPe(), expr,
           fileName, lineNum, formatted.data());
}


bool CmiGetIdle() { return idle_condition; }

void CmiSetIdle(bool idle) { idle_condition = idle; }

double CmiGetIdleTime() { return idle_time; }

void CmiSetIdleTime(double time) { idle_time = time; }

/*****************************************************************************
 *
 * Command-Line Argument (CLA) parsing routines.
 *
 *****************************************************************************/

static int usageChecked =
    0; /* set when argv has been searched for a usage request */
static int printUsage = 0; /* if set, print command-line usage information */
static const char *CLAformatString = "%20s %10s %s\n";

/** This little list of CLA's holds the argument descriptions until it's
   safe to print them--it's needed because the netlrts- versions don't have
   printf until they're pretty well started.
 */
typedef struct {
  const char *arg;   /* Flag name, like "-foo"*/
  const char *param; /* Argument's parameter type, like "integer" or "none"*/
  const char *desc;  /* Human-readable description of what it does */
} CLA;
static int CLAlistLen = 0;
static int CLAlistMax = 0;
static CLA *CLAlist = NULL;

/** Add this CLA */
static void CmiAddCLA(const char *arg, const char *param, const char *desc) {
  int i;
  if (CmiMyPe() != 0)
    return; /*Don't bother if we're not PE 0*/
  if (desc == NULL)
    return;           /*It's an internal argument*/
  if (usageChecked) { /* Printf should work now */
    if (printUsage)
      CmiPrintf(CLAformatString, arg, param, desc);
  } else { /* Printf doesn't work yet-- just add to the list.
        This assumes the const char *'s are static references,
        which is probably reasonable. */
    CLA *temp;
    i = CLAlistLen++;
    if (CLAlistLen > CLAlistMax) { /*Grow the CLA list */
      CLAlistMax = 16 + 2 * CLAlistLen;
      temp = (CLA *)realloc(CLAlist, sizeof(CLA) * CLAlistMax);
      if (temp != NULL) {
        CLAlist = temp;
      } else {
        free(CLAlist);
        CmiAbort("Reallocation failed for CLAlist\n");
      }
    }
    CLAlist[i].arg = arg;
    CLAlist[i].param = param;
    CLAlist[i].desc = desc;
  }
}

/** Print out the stored list of CLA's */
static void CmiPrintCLAs(void) {
  int i;
  if (CmiMyPe() != 0)
    return; /*Don't bother if we're not PE 0*/
  CmiPrintf("Converse Machine Command-line Parameters:\n ");
  CmiPrintf(CLAformatString, "Option:", "Parameter:", "Description:");
  for (i = 0; i < CLAlistLen; i++) {
    CLA *c = &CLAlist[i];
    CmiPrintf(CLAformatString, c->arg, c->param, c->desc);
  }
}

/**
 * Determines if command-line usage information should be printed--
 * that is, if a "-?", "-h", or "--help" flag is present.
 * Must be called after printf is setup.
 */
void CmiArgInit(char **argv) {
  int i;
  // CmiLock(_smp_mutex);
  for (i = 0; argv[i] != NULL; i++) {
    if (0 == strcmp(argv[i], "-?") || 0 == strcmp(argv[i], "-h") ||
        0 == strcmp(argv[i], "--help")) {
      printUsage = 1;
      /* Don't delete arg:  CmiDeleteArgs(&argv[i],1);
        Leave it there for user program to see... */
      CmiPrintCLAs();
    }
  }
  if (CmiMyPe() == 0) { /* Throw away list of stored CLA's */
    CLAlistLen = CLAlistMax = 0;
    free(CLAlist);
    CLAlist = NULL;
  }
  usageChecked = 1;
  // CmiUnlock(_smp_mutex);
}

/** Return 1 if we're currently printing command-line usage information. */
int CmiArgGivingUsage(void) { return (CmiMyPe() == 0) && printUsage; }

/** Identifies the module that accepts the following command-line parameters */
void CmiArgGroup(const char *parentName, const char *groupName) {
  if (CmiArgGivingUsage()) {
    if (groupName == NULL)
      groupName = parentName; /* Start of a new group */
    CmiPrintf("\n%s Command-line Parameters:\n", groupName);
  }
}

/** Count the number of non-NULL arguments in list*/
int CmiGetArgc(char **argv) {
  int i = 0, argc = 0;
  if (argv)
    while (argv[i++] != NULL)
      argc++;
  return argc;
}

/** Return a new, heap-allocated copy of the argv array*/
char **CmiCopyArgs(char **argv) {
  int argc = CmiGetArgc(argv);
  char **ret = (char **)malloc(sizeof(char *) * (argc + 1));
  int i;
  for (i = 0; i <= argc; i++)
    ret[i] = argv[i];
  return ret;
}

/** Free the copied argv array*/
void CmiFreeArgs(char **argv) { free(argv); }

/** Delete the first k argument from the given list, shifting
all other arguments down by k spaces.
e.g., argv=={"a","b","c","d",NULL}, k==3 modifies
argv={"d",NULL,"c","d",NULL}
*/
void CmiDeleteArgs(char **argv, int k) {
  int i = 0;
  while ((argv[i] = argv[i + k]) != NULL)
    i++;
}

/** Find the given argment and string option in argv.
If the argument is present, set the string option and
delete both from argv.  If not present, return NULL.
e.g., arg=="-name" returns "bob" from
argv=={"a.out","foo","-name","bob","bar"},
and sets argv={"a.out","foo","bar"};
*/
int CmiGetArgStringDesc(char **argv, const char *arg, char **optDest,
                        const char *desc) {
  int i;
  CmiAddCLA(arg, "string", desc);
  for (i = 0; argv[i] != NULL; i++)
    if (0 == strcmp(argv[i], arg)) { /*We found the argument*/
      if (argv[i + 1] == NULL)
        CmiAbort("Argument not complete!");
      *optDest = argv[i + 1];
      CmiDeleteArgs(&argv[i], 2);
      return 1;
    }
  return 0; /*Didn't find the argument*/
}
int CmiGetArgString(char **argv, const char *arg, char **optDest) {
  return CmiGetArgStringDesc(argv, arg, optDest, "");
}

/** Find the given argument and floating-point option in argv.
Remove it and return 1; or return 0.
*/
int CmiGetArgDoubleDesc(char **argv, const char *arg, double *optDest,
                        const char *desc) {
  char *number = NULL;
  CmiAddCLA(arg, "number", desc);
  if (!CmiGetArgStringDesc(argv, arg, &number, NULL))
    return 0;
  if (1 != sscanf(number, "%lg", optDest))
    return 0;
  return 1;
}
int CmiGetArgDouble(char **argv, const char *arg, double *optDest) {
  return CmiGetArgDoubleDesc(argv, arg, optDest, "");
}

/* Parse a size, optionally suffixed with K/M/G (e.g. "8M" == 8388608). */
double CmiReadSize(const char *str) {
  double val;
  if (strpbrk(str, "Gg")) {
    val = atof(str);
    val *= 1024ll * 1024 * 1024;
  } else if (strpbrk(str, "Mm")) {
    val = atof(str);
    val *= 1024 * 1024;
  } else if (strpbrk(str, "Kk")) {
    val = atof(str);
    val *= 1024;
  } else {
    val = atof(str);
  }
  return val;
}

/** Find the given argument and integer option in argv.
If the argument is present, parse and set the numeric option,
delete both from argv, and return 1. If not present, return 0.
e.g., arg=="-pack" matches argv=={...,"-pack","27",...},
argv=={...,"-pack0xf8",...}, and argv=={...,"-pack=0777",...};
but not argv=={...,"-packsize",...}.
*/
int CmiGetArgIntDesc(char **argv, const char *arg, int *optDest,
                     const char *desc) {
  int i;
  int argLen = strlen(arg);
  CmiAddCLA(arg, "integer", desc);
  for (i = 0; argv[i] != NULL; i++)
    if (0 ==
        strncmp(argv[i], arg, argLen)) { /*We *may* have found the argument*/
      const char *opt = NULL;
      int nDel = 0;
      switch (argv[i][argLen]) {
      case 0: /* like "-p","27" */
        opt = argv[i + 1];
        nDel = 2;
        break;
      case '=': /* like "-p=27" */
        opt = &argv[i][argLen + 1];
        nDel = 1;
        break;
      case '-':
      case '+':
      case '0':
      case '1':
      case '2':
      case '3':
      case '4':
      case '5':
      case '6':
      case '7':
      case '8':
      case '9':
        /* like "-p27" */
        opt = &argv[i][argLen];
        nDel = 1;
        break;
      default:
        continue; /*False alarm-- skip it*/
      }
      if (opt == NULL) {
        fprintf(stderr,
                "Command-line flag '%s' expects a numerical argument, "
                "but none was provided\n",
                arg);
        CmiAbort("Bad command-line argument\n");
      }
      if (sscanf(opt, "%i", optDest) < 1) {
        /*Bad command line argument-- die*/
        fprintf(stderr,
                "Cannot parse %s option '%s' "
                "as an integer.\n",
                arg, opt);
        CmiAbort("Bad command-line argument\n");
      }
      CmiDeleteArgs(&argv[i], nDel);
      return 1;
    }
  return 0; /*Didn't find the argument-- dest is unchanged*/
}
int CmiGetArgInt(char **argv, const char *arg, int *optDest) {
  return CmiGetArgIntDesc(argv, arg, optDest, "");
}

int CmiGetArgLongDesc(char **argv, const char *arg, CmiInt8 *optDest,
                      const char *desc) {
  int i;
  int argLen = strlen(arg);
  CmiAddCLA(arg, "integer", desc);
  for (i = 0; argv[i] != NULL; i++)
    if (0 ==
        strncmp(argv[i], arg, argLen)) { /*We *may* have found the argument*/
      const char *opt = NULL;
      int nDel = 0;
      switch (argv[i][argLen]) {
      case 0: /* like "-p","27" */
        opt = argv[i + 1];
        nDel = 2;
        break;
      case '=': /* like "-p=27" */
        opt = &argv[i][argLen + 1];
        nDel = 1;
        break;
      case '-':
      case '+':
      case '0':
      case '1':
      case '2':
      case '3':
      case '4':
      case '5':
      case '6':
      case '7':
      case '8':
      case '9':
        /* like "-p27" */
        opt = &argv[i][argLen];
        nDel = 1;
        break;
      default:
        continue; /*False alarm-- skip it*/
      }
      if (opt == NULL) {
        fprintf(stderr,
                "Command-line flag '%s' expects a numerical argument, "
                "but none was provided\n",
                arg);
        CmiAbort("Bad command-line argument\n");
      }
      if (sscanf(opt, "%" SCNd64, optDest) < 1) {
        /*Bad command line argument-- die*/
        fprintf(stderr,
                "Cannot parse %s option '%s' "
                "as a long integer.\n",
                arg, opt);
        CmiAbort("Bad command-line argument\n");
      }
      CmiDeleteArgs(&argv[i], nDel);
      return 1;
    }
  return 0; /*Didn't find the argument-- dest is unchanged*/
}
int CmiGetArgLong(char **argv, const char *arg, CmiInt8 *optDest) {
  return CmiGetArgLongDesc(argv, arg, optDest, "");
}

/** Find the given argument in argv.  If present, delete
it and return 1; if not present, return 0.
e.g., arg=="-foo" matches argv=={...,"-foo",...} but not
argv={...,"-foobar",...}.
*/
int CmiGetArgFlagDesc(char **argv, const char *arg, const char *desc) {
  int i;
  CmiAddCLA(arg, "", desc);
  for (i = 0; argv[i] != NULL; i++)
    if (0 == strcmp(argv[i], arg)) { /*We found the argument*/
      CmiDeleteArgs(&argv[i], 1);
      return 1;
    }
  return 0; /*Didn't find the argument*/
}
int CmiGetArgFlag(char **argv, const char *arg) {
  return CmiGetArgFlagDesc(argv, arg, "");
}

void CmiDeprecateArgInt(char **argv, const char *arg, const char *desc,
                        const char *warning) {
  int dummy = 0, found = CmiGetArgIntDesc(argv, arg, &dummy, desc);

  if (found)
    CmiPrintf("%s\n", warning);
}

#ifdef _WIN32
// SRW locks: user-mode when uncontended, no destructor, and like the default
// pthread mutex they are not recursive.
CmiNodeLock CmiCreateLock() {
  CmiNodeLock lock = (CmiNodeLock)malloc(sizeof(SRWLOCK));
  InitializeSRWLock(lock);
  return lock;
}

void CmiDestroyLock(CmiNodeLock lock) { free(lock); }

void CmiLock(CmiNodeLock lock) { AcquireSRWLockExclusive(lock); }

void CmiUnlock(CmiNodeLock lock) { ReleaseSRWLockExclusive(lock); }

// 0 on success, like pthread_mutex_trylock.
int CmiTryLock(CmiNodeLock lock) { return !TryAcquireSRWLockExclusive(lock); }
#else
CmiNodeLock CmiCreateLock() {
  CmiNodeLock lock = (CmiNodeLock)malloc(sizeof(pthread_mutex_t));
  pthread_mutex_init(lock, NULL);
  return lock;
}

void CmiDestroyLock(CmiNodeLock lock) {
  pthread_mutex_destroy(lock);
  free(lock);
}

void CmiLock(CmiNodeLock lock) { pthread_mutex_lock(lock); }

void CmiUnlock(CmiNodeLock lock) { pthread_mutex_unlock(lock); }

int CmiTryLock(CmiNodeLock lock) { return pthread_mutex_trylock(lock); }
#endif

// empty function to satisfy charm
void CommunicationServerThread(int sleepTime) {}

// start and stop interop schedulers

// interopExitFlag is the sticky record of a stop request, as in classic
// Converse, whose loop checks it at the top and clears it when it breaks.
// A stop can arrive before the pass starts -- with one PE, _initDone runs
// inside CharmBeginInit and stops the scheduler before CharmFinishInit starts
// it -- and CsdScheduler(-1) clears stopFlag on entry, so check the flag first.
void StartInteropScheduler() {
  if (!CpvAccess(interopExitFlag))
    CsdScheduler(-1);
  CpvAccess(interopExitFlag) = 0;
  CmiNodeAllBarrier();
  // Rank 0 goes back to the program, which may not poll the network before
  // the next pass, so the sends the backend still holds go out first. Not
  // after ConverseExit, which has flushed and may have given up.
  if (CmiMyRank() == 0 &&
      std::atomic_load_explicit(&numPEsReadyForExit,
                                std::memory_order_acquire) == 0)
    comm_backend::flushSends(false);
}

// Ends the current StartInteropScheduler pass on this PE. Classic Converse's
// scheduler loop polls interopExitFlag; this one only checks stopFlag, so set
// both.
void StopInteropScheduler() {
  CpvAccess(interopExitFlag) = 1;
  CsdExitScheduler();
}

int CmiMemoryIs(int flag)
{
	return (CmiMemoryIs_flag&flag)==flag;
}

void CmiMemoryIsSetFlag(int flag) { CmiMemoryIs_flag |= flag; }

static char *CopyMsg(char *msg, int len) {
  char *copy = (char *)CmiAlloc(len);
#if CMK_ERROR_CHECKING
  if (!copy) {
    CmiAbort("Error: out of memory in machine layer\n");
  }
#endif
  memcpy(copy, msg, len);
  return copy;
}

void CmiForwardMsgToPeers(int size, char *msg) {
  /* FIXME: now it's just a flat p2p send!! When node size is large,
   * it should also be sent in a tree
   */

  int exceptRank = CmiMyRank();
  if (CmiMsgIsNokeep(msg)) {
    for (int i = 0; i < exceptRank; i++) {
      CmiReference(msg);
      CmiPushPE(i, msg);
    }
    for (int i = exceptRank + 1; i < CmiMyNodeSize(); i++) {
      CmiReference(msg);
      CmiPushPE(i, msg);
    }
  } else {
    for (int i = 0; i < exceptRank; i++) {
      CmiPushPE(i, CopyMsg(msg, size));
    }
    for (int i = exceptRank + 1; i < CmiMyNodeSize(); i++) {
      CmiPushPE(i, CopyMsg(msg, size));
    }
  }
}

// partitions

void CmiSetNumPartitions(int nump) { _partitionInfo.numPartitions = nump; }

void CmiSetMasterPartition(void) {
  if (!CmiMyNodeGlobal() && _partitionInfo.type != PARTITION_DEFAULT) {
    CmiAbort("setMasterPartition used with incompatible option\n");
  }
  _partitionInfo.type = PARTITION_MASTER;
}

void CmiSetPartitionSizes(char *sizes) {
  int length = strlen(sizes);
  _partitionInfo.partsizes = (char *)malloc((length + 1) * sizeof(char));

  if (!CmiMyNodeGlobal() && _partitionInfo.type != PARTITION_DEFAULT) {
    CmiAbort("setPartitionSizes used with incompatible option\n");
  }

  memcpy(_partitionInfo.partsizes, sizes, length * sizeof(char));
  _partitionInfo.partsizes[length] = '\0';
  _partitionInfo.type = PARTITION_PREFIX;
}

void CmiSetPartitionScheme(int scheme) {
  _partitionInfo.scheme = scheme;
  _partitionInfo.isTopoaware = 1;
}

void CmiSetCustomPartitioning(void) {
  _partitionInfo.scheme = 100;
  _partitionInfo.isTopoaware = 1;
}

static void create_partition_map(char **argv) {
  char *token, *tptr;
  int i;

  _partitionInfo.numPartitions = 1;
  _partitionInfo.type = PARTITION_DEFAULT;
  _partitionInfo.partsizes = NULL;
  _partitionInfo.scheme = 0;
  _partitionInfo.isTopoaware = 0;

  if (!CmiGetArgIntDesc(argv, "+partitions", &_partitionInfo.numPartitions,
                        "number of partitions")) {
    CmiGetArgIntDesc(argv, "+replicas", &_partitionInfo.numPartitions,
                     "number of partitions");
  }

#if CMK_MULTICORE
  if (_partitionInfo.numPartitions != 1) {
    CmiAbort("+partitions other than 1 is not allowed for multicore build\n");
  }
#endif

  _partitionInfo.partitionSize =
      (int *)calloc(_partitionInfo.numPartitions, sizeof(int));
  _partitionInfo.partitionPrefix =
      (int *)calloc(_partitionInfo.numPartitions, sizeof(int));

  if (CmiGetArgFlagDesc(argv, "+master_partition",
                        "assign a process as master partition")) {
    _partitionInfo.type = PARTITION_MASTER;
  }

  if (CmiGetArgStringDesc(argv, "+partition_sizes", &_partitionInfo.partsizes,
                          "size of partitions")) {
    if (!CmiMyNodeGlobal() && _partitionInfo.type != PARTITION_DEFAULT) {
      CmiAbort("+partition_sizes used with incompatible option, possibly "
               "+master_partition\n");
    }
    _partitionInfo.type = PARTITION_PREFIX;
  }

  if (CmiGetArgFlagDesc(argv, "+partition_topology",
                        "topology aware partitions")) {
    _partitionInfo.isTopoaware = 1;
    _partitionInfo.scheme = 1;
  }

  if (CmiGetArgIntDesc(argv, "+partition_topology_scheme",
                       &_partitionInfo.scheme,
                       "topology aware partitioning scheme")) {
    _partitionInfo.isTopoaware = 1;
  }

  if (CmiGetArgFlagDesc(argv, "+use_custom_partition",
                        "custom partitioning scheme")) {
    _partitionInfo.scheme = 100;
    _partitionInfo.isTopoaware = 1;
  }

  if (_partitionInfo.type == PARTITION_DEFAULT) {
    if ((_Cmi_numnodes_global % _partitionInfo.numPartitions) != 0) {
      CmiAbort("Number of partitions does not evenly divide number of "
               "processes. Aborting\n");
    }
    _partitionInfo.partitionPrefix[0] = 0;
    _partitionInfo.partitionSize[0] =
        _Cmi_numnodes_global / _partitionInfo.numPartitions;
    for (i = 1; i < _partitionInfo.numPartitions; i++) {
      _partitionInfo.partitionSize[i] = _partitionInfo.partitionSize[i - 1];
      _partitionInfo.partitionPrefix[i] =
          _partitionInfo.partitionPrefix[i - 1] +
          _partitionInfo.partitionSize[i - 1];
    }
    _partitionInfo.myPartition =
        _Cmi_mynode_global / _partitionInfo.partitionSize[0];
  } else if (_partitionInfo.type == PARTITION_MASTER) {
    if (((_Cmi_numnodes_global - 1) % (_partitionInfo.numPartitions - 1)) !=
        0) {
      CmiAbort("Number of non-master partitions does not evenly divide number "
               "of processes minus one. Aborting\n");
    }
    _partitionInfo.partitionSize[0] = 1;
    _partitionInfo.partitionPrefix[0] = 0;
    _partitionInfo.partitionSize[1] =
        (_Cmi_numnodes_global - 1) / (_partitionInfo.numPartitions - 1);
    _partitionInfo.partitionPrefix[1] = 1;
    for (i = 2; i < _partitionInfo.numPartitions; i++) {
      _partitionInfo.partitionSize[i] = _partitionInfo.partitionSize[i - 1];
      _partitionInfo.partitionPrefix[i] =
          _partitionInfo.partitionPrefix[i - 1] +
          _partitionInfo.partitionSize[i - 1];
    }
    _partitionInfo.myPartition =
        1 + (_Cmi_mynode_global - 1) / _partitionInfo.partitionSize[1];
    if (!_Cmi_mynode_global)
      _partitionInfo.myPartition = 0;
  } else if (_partitionInfo.type == PARTITION_PREFIX) {
    token = strtok_r(_partitionInfo.partsizes, ",", &tptr);
    while (token) {
      int i, j;
      int hasdash = 0, hascolon = 0, hasdot = 0;
      int start, end, stride = 1, block = 1, size;
      for (i = 0; i < strlen(token); i++) {
        if (token[i] == '-')
          hasdash = 1;
        else if (token[i] == ':')
          hascolon = 1;
        else if (token[i] == '.')
          hasdot = 1;
      }
      if (hasdash) {
        if (hascolon) {
          if (hasdot) {
            if (sscanf(token, "%d-%d:%d.%d#%d", &start, &end, &stride, &block,
                       &size) != 5)
              printf("Warning: Check the format of \"%s\".\n", token);
          } else {
            if (sscanf(token, "%d-%d:%d#%d", &start, &end, &stride, &size) != 4)
              printf("Warning: Check the format of \"%s\".\n", token);
          }
        } else {
          if (sscanf(token, "%d-%d#%d", &start, &end, &size) != 3)
            printf("Warning: Check the format of \"%s\".\n", token);
        }
      } else {
        if (sscanf(token, "%d#%d", &start, &size) != 2) {
          printf("Warning: Check the format of \"%s\".\n", token);
        }
        end = start;
      }
      if (block > stride) {
        printf("Warning: invalid block size in \"%s\" ignored.\n", token);
        block = 1;
      }
      for (i = start; i <= end; i += stride) {
        for (j = 0; j < block; j++) {
          if (i + j > end)
            break;
          _partitionInfo.partitionSize[i + j] = size;
        }
      }
      token = strtok_r(NULL, ",", &tptr);
    }
    _partitionInfo.partitionPrefix[0] = 0;
    _partitionInfo.myPartition = 0;
    for (i = 1; i < _partitionInfo.numPartitions; i++) {
      if (_partitionInfo.partitionSize[i - 1] <= 0) {
        CmiAbort("Partition size has to be greater than zero.\n");
      }
      _partitionInfo.partitionPrefix[i] =
          _partitionInfo.partitionPrefix[i - 1] +
          _partitionInfo.partitionSize[i - 1];
      if ((_Cmi_mynode_global >= _partitionInfo.partitionPrefix[i]) &&
          (_Cmi_mynode_global < (_partitionInfo.partitionPrefix[i] +
                                 _partitionInfo.partitionSize[i]))) {
        _partitionInfo.myPartition = i;
      }
    }
    if (_partitionInfo.partitionSize[i - 1] <= 0) {
      CmiAbort("Partition size has to be greater than zero.\n");
    }
  }
  Cmi_mynode =
      Cmi_mynode - _partitionInfo.partitionPrefix[_partitionInfo.myPartition];

  if (_partitionInfo.isTopoaware) {
    CmiAbort("Partition aware not implemented yet\n");
  }
}

int node_lToGTranslate(int node, int partition) {
  int rank;
  if (_partitionInfo.type == PARTITION_SINGLETON) {
    return node;
  } else if (_partitionInfo.type == PARTITION_DEFAULT) {
    rank = (partition * _partitionInfo.partitionSize[0]) + node;
  } else if (_partitionInfo.type == PARTITION_MASTER) {
    if (partition == 0) {
      rank = 0;
    } else {
      rank = 1 + ((partition - 1) * _partitionInfo.partitionSize[1]) + node;
    }
  } else if (_partitionInfo.type == PARTITION_PREFIX) {
    rank = _partitionInfo.partitionPrefix[partition] + node;
  } else {
    CmiAbort("Partition type did not match any of the supported types\n");
  }
  if (_partitionInfo.isTopoaware) {
    return _partitionInfo.nodeMap[rank];
  } else {
    return rank;
  }
}

int pe_lToGTranslate(int pe, int partition) {
  if (_partitionInfo.type == PARTITION_SINGLETON)
    return pe;

  if (pe < CmiPartitionSize(partition) * CmiMyNodeSize()) {
    return node_lToGTranslate(CmiNodeOf(pe), partition) * CmiMyNodeSize() +
           CmiRankOf(pe);
  }

  return CmiNumPesGlobal() +
         node_lToGTranslate(pe - CmiPartitionSize(partition) * CmiMyNodeSize(),
                            partition);
}

int CmiMyPeGlobal(void) {
  return CmiGetPeGlobal(CmiGetState()->pe, CmiMyPartition());
}

void CmiCreatePartitions(char **argv) {
  _Cmi_numnodes_global = Cmi_numnodes;
  _Cmi_mynode_global = Cmi_mynode;
  _Cmi_numpes_global = Cmi_npes;
  Cmi_nodestartGlobal = _Cmi_mynode_global * Cmi_mynodesize;
  create_partition_map(argv);

  /* create_partition_map() rebases Cmi_mynode onto this partition; the rest of
     the run size has to follow, because everything above Converse (Charm++'s
     PE numbering, the spanning trees, the reductions) counts within a
     partition. The global values stay available as _Cmi_*_global, and
     CmiNodeToGlobal() maps back whenever the backend is addressed. */
  Cmi_numnodes = _partitionInfo.partitionSize[_partitionInfo.myPartition];
  Cmi_npes = Cmi_numnodes * Cmi_mynodesize;
  Cmi_nodestart = Cmi_mynode * Cmi_mynodesize;

  if (_partitionInfo.numPartitions > 1 && _Cmi_mynode_global == 0) {
    printf("Reconverse> %d partitions, %d processes and %d PEs each\n",
           _partitionInfo.numPartitions, Cmi_numnodes, Cmi_npes);
  }
}

// Since we are not implementing converse level seed balancers yet
void LBTopoInit() {}

int CmiDeliverMsgs(int maxmsgs)
{
  return CsdScheduler(maxmsgs);
}
