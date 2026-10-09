//+pe <N> threads, each running a scheduler
#include "barrier.h"
#include "converse_internal.h"
#include "queue.h"
#include "taskqueue.h"
#include "scheduler.h"

#include <algorithm>
#include <csignal>
#include <cinttypes>
#include <conv-rdma.h>
#include <cstdarg>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string>
#include <thread>
#include <vector>
#include <sys/time.h>
#include <unistd.h>
#if defined(__GLIBC__) || defined(__APPLE__)
#define CMK_HAS_EXECINFO_H 1
#include <execinfo.h>
#else
#define CMK_HAS_EXECINFO_H 0
#endif

// GLOBALS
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
CsvDeclare(CmiNodeLock, CsdNodeQueueLock);
double Cmi_startTime;
CmiSpanningTreeInfo *_topoTree = NULL;
int CharmLibInterOperate;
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
static int CmiMemoryIs_flag=0;
CsvDeclare(CmiIpcManager*, coreIpcManager_);
int Cmi_usched;
int Cmi_initret;

CmiNodeLock CmiMemLock_lock;
CpvDeclare(int, isHelperOn);
//partition
PartitionInfo _partitionInfo;
int _Cmi_mype_global;
int _Cmi_numpes_global;
int _Cmi_mynode_global;
int _Cmi_numnodes_global;
int Cmi_nodestartGlobal;
int backend_poll_freq;
int backend_poll_thread;

void (*CmiTraceFn)(char **argv) = nullptr;
void (*CmiCcsInitFn)(char **argv) = nullptr;
void (*CmiIsomallocInitFn)(char **argv) = nullptr;

void CldModuleInit(char **);

#if CMK_SHRINK_EXPAND
// Cluster-global rescale generation: the membership epoch agreed by every
// rank through the coordinator, bumped by the comm backend on each committed
// reconfiguration. Charm++ uses it as the floor for location-cache epochs.
// Unlike any per-process reset counter it does not diverge between original
// survivors and newcomer-lineage ranks.
int _rescaleGeneration = 0;

// Set by ConverseCleanup just before the longjmp and read on the way back
// into ConverseInit. While true, ConverseInit takes the survivor path: the
// comm backend, the per-PE queues, the handler tables, and the wall-clock
// epoch are all already live and must not be recreated.
bool _shrinkexpand_restarting = false;
static int _shrinkexpand_new_numnodes = 0;
static int _shrinkexpand_my_node = 0;

// Identity this process will carry after the rescale, handed over by
// ConverseCleanup because it is the one that saw the committed view.
void CmiSetRescaleRestartState(int myNode, int numNodes) {
  _shrinkexpand_my_node = myNode;
  _shrinkexpand_new_numnodes = numNodes;
}

#endif

// PE LOCALS that need global access sometimes
static ConverseQueue<void *> **Cmi_queues; // array of queue pointers

// PE LOCALS
thread_local int Cmi_myrank;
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

// Charm++ registers CcsInit here from charm_main. Reconverse has no
// ConverseCommonInit, which is where classic Converse calls CcsInit, so the
// hook mirrors registerTraceInit: converseRunPe invokes it on every PE before
// the start function, keeping the handler-registration order identical on
// survivors and newcomers.
void registerCcsInit(void (*fn)(char **argv)) {
  CmiCcsInitFn = fn;
}

void registerIsomallocInit(void (*fn)(char **argv)) {
  CmiIsomallocInitFn = fn;
}

void CommLocalHandler(comm_backend::Status status) {
  CmiFree(const_cast<void *>(status.local_buf));
}

#if CMK_SHRINK_EXPAND
// SIGUSR1 dumps what this process is doing: how far initialization has got,
// how much traffic it has seen, and whether anything is queued. It answers the
// question a stalled rescale always raises first, which is whether the network
// stopped delivering or the runtime above it is waiting for something that was
// never sent. Cheap enough to leave in: two relaxed increments per message and
// a pointer store per phase.
const char *se_phase = "boot";

// True when this process entered the job through the coordinator as a
// newcomer rather than starting with it.
static bool se_joinedAsNewcomer = false;

// Stamps for the rescale breakdown Charm++ prints; it owns the storage.
extern double rescale_t_lrtsinit_done;
extern double rescale_t_converserunpe_enter;
extern double rescale_t_commoninit_done;
extern double rescale_wall_now();

std::atomic<long> se_amSent{0};
std::atomic<long> se_amRecv{0};
// Arrival histogram by handler index, for attributing a message storm.
// 256 slots is far beyond any real handler count.
std::atomic<long> se_amRecvByHandler[256];
// Per-destination-node cumulative send counts, for the targeted rescale drain
// (quiet probe): traffic toward doomed node d has stopped exactly when
// sum-over-processes(se_sentToNode[d]) equals d's se_amRecv, in two
// consecutive samples. Bumped at the same four sites as se_amSent so the two
// views can never disagree about what counts as a send. Fixed cap keeps the
// bump lock-free and realloc-free across rescales.
enum { SE_SENTTO_MAX = 4096 };
std::atomic<long> se_sentToNode[SE_SENTTO_MAX];
// The per-destination view deliberately EXCLUDES broadcast-relay messages
// (handler Cmi_bcastHandler / Cmi_nodeBcastHandler): an application that
// broadcasts every iteration keeps every PE -- doomed ones included -- in the
// relay tree until the cut, so bcast traffic toward a doomed PE never stops
// and would keep the quiet probe from ever settling. In-flight broadcasts at
// the cut are drained by the global flush regardless; the probe only needs
// the point-to-point traffic (element forwards, location updates) to have
// drained. se_p2pRecv is the matching arrival-side filter.
extern int Cmi_bcastHandler;
extern int Cmi_nodeBcastHandler;
std::atomic<long> se_p2pRecv{0};
#  define SE_COUNT_SEND(node, hid)                                            \
    do {                                                                       \
      se_amSent.fetch_add(1, std::memory_order_relaxed);                       \
      if ((unsigned)(node) < (unsigned)SE_SENTTO_MAX &&                        \
          (hid) != Cmi_bcastHandler && (hid) != Cmi_nodeBcastHandler)          \
        se_sentToNode[node].fetch_add(1, std::memory_order_relaxed);           \
    } while (0)
#  define SE_PHASE(p) (se_phase = (p))

static void se_dumpState(int) {
  {
    char buf[512];
    int off = 0;
    for (int h = 0; h < 256 && off < 400; h++) {
      long c = se_amRecvByHandler[h].load(std::memory_order_relaxed);
      if (c > 0) off += snprintf(buf + off, sizeof(buf) - off, " h%d:%ld", h, c);
    }
    fprintf(stderr, "[%d] recv-by-handler:%s\n", CmiMyPe(), buf);
  }
  fprintf(stderr,
          "[%d] rescale dump: node %d of %d, phase=%s, am sent=%ld recv=%ld, "
          "localq=%zu nodeq=%zu schedq_nonempty=%d\n",
          CmiMyPe(), CmiMyNode(), CmiNumNodes(), se_phase,
          se_amSent.load(std::memory_order_relaxed),
          se_amRecv.load(std::memory_order_relaxed),
          Cmi_queues && Cmi_queues[CmiMyRank()] ? Cmi_queues[CmiMyRank()]->size()
                                                : (size_t)0,
          CmiNodeQueue ? CmiNodeQueue->size() : (size_t)0,
          CpvInitialized(CsdSchedQueue) && CpvAccess(CsdSchedQueue)
              ? (QueueEmpty(CpvAccess(CsdSchedQueue)) ? 0 : 1)
              : -1);
  fflush(stderr);
}
// Deliver everything already queued on this PE without returning to the
// scheduler. Used by a departing node during the pre-teardown rescale flush:
// its queued messages are strays for elements that were evacuated off it, and
// delivering them lets the location layer forward each to the element's new
// host while the transport still includes everyone. Left queued, they would
// exit with the process. Survivors never call this -- their queues survive the
// longjmp and are drained by the restore machinery.
int CmiRescalePumpQueuesOnce(void) {
  int delivered = 0;
  ConverseQueue<void *> *queue = CmiGetQueue(CmiMyRank());
  ConverseNodeQueue<void *> *nodeQueue = CmiGetNodeQueue();
  bool moved = true;
  while (moved) {
    moved = false;
    if (nodeQueue && !nodeQueue->empty()) {
      auto r = nodeQueue->pop();
      if (r) {
        CmiHandleMessage(r.value());
        delivered++;
        moved = true;
      }
    }
    // The reordering window holds messages that have arrived but not yet run.
    // A departing process draining its queues has to hand those over too, or
    // it will exit still holding them and call itself quiet.
    {
      void *held = CmiRandomizedQueueTake();
      if (held != NULL) {
        CmiHandleMessage(held);
        delivered++;
        moved = true;
      }
    }
    if (queue && !queue->empty()) {
      auto r = queue->pop();
      if (r) {
        CmiHandleMessage(r.value());
        delivered++;
        moved = true;
      }
    }
    if (CpvInitialized(CsdSchedQueue) && CpvAccess(CsdSchedQueue) &&
        !QueueEmpty(CpvAccess(CsdSchedQueue))) {
      void *m = QueueTop(CpvAccess(CsdSchedQueue));
      QueuePop(CpvAccess(CsdSchedQueue));
      if (m) {
        CmiHandleMessage(m);
        delivered++;
        moved = true;
      }
    }
  }
  return delivered;
}

// The survivor's counterpart of the pump. A survivor's queues are delivered
// after the restore, not now, but a spanning-tree broadcast copy among them
// still owes its subtree a relay in the world it was addressed in; done after
// the restore, the relay would run on renumbered nodes and part of the old
// subtree would never receive it. Relay every such copy now and put it back
// as a plain local delivery. Order within the queue is kept; the randomized
// window's held messages go back behind it, which that window permits.
int CmiRescaleRelayBroadcast(void *msg);  // collectives.cpp
int CmiRescaleRelayQueuedBroadcasts(void) {
#if SPANTREE
  int relayed = 0;
  std::vector<void *> held;
  ConverseQueue<void *> *queue = CmiGetQueue(CmiMyRank());
  while (queue && !queue->empty()) {
    auto r = queue->pop();
    if (!r) break;
    held.push_back(r.value());
  }
  while (void *m = CmiRandomizedQueueTake()) held.push_back(m);
  for (void *m : held) {
    relayed += CmiRescaleRelayBroadcast(m);
    queue->push(m);
  }
  held.clear();
  ConverseNodeQueue<void *> *nodeQueue = CmiGetNodeQueue();
  while (nodeQueue && !nodeQueue->empty()) {
    auto r = nodeQueue->pop();
    if (!r) break;
    held.push_back(r.value());
  }
  for (void *m : held) {
    relayed += CmiRescaleRelayBroadcast(m);
    nodeQueue->push(m);
  }
  return relayed;
#else
  return 0;
#endif
}

long CmiRescaleAmSent(void) {
  return se_amSent.load(std::memory_order_relaxed);
}
long CmiRescaleAmRecv(void) {
  return se_amRecv.load(std::memory_order_relaxed);
}
long CmiRescaleAmSentTo(int node) {
  if ((unsigned)node >= (unsigned)SE_SENTTO_MAX) return 0;
  return se_sentToNode[node].load(std::memory_order_relaxed);
}
long CmiRescaleAmRecvP2p(void) {
  return se_p2pRecv.load(std::memory_order_relaxed);
}
// Called once the flush has verified that nothing is in flight. The counters
// must restart from zero each epoch: they are per-process cumulative totals,
// and a departing process takes its share of both sums with it, leaving the
// survivors' sent/arrived sums offset by a constant no later flush could ever
// close (observed: the second rescale's flush spinning to its round cap).
void CmiRescaleResetAmCounters(void) {
  se_amSent.store(0, std::memory_order_relaxed);
  se_amRecv.store(0, std::memory_order_relaxed);
  for (int i = 0; i < SE_SENTTO_MAX; i++)
    se_sentToNode[i].store(0, std::memory_order_relaxed);
  se_p2pRecv.store(0, std::memory_order_relaxed);
}

#else
#  define SE_COUNT_SEND(node, hid) ((void)0)
#  define SE_PHASE(p) ((void)0)
#endif

// Occupies slot 0 of every handler table; see CmiInitState.
void CmiHandlerReservedSlot(void *msg) {
  (void)msg;
  CmiAbort("A message was sent to handler index 0, which is reserved. This "
           "usually means a handler index was never assigned.\n");
}

void CommRemoteHandler(comm_backend::Status status) {
  CmiMessageHeader *header = (CmiMessageHeader *)status.local_buf;
#if CMK_SHRINK_EXPAND
  se_amRecv.fetch_add(1, std::memory_order_relaxed);
  {
    const int h = header->handlerId;
    if (h != Cmi_bcastHandler && h != Cmi_nodeBcastHandler)
      se_p2pRecv.fetch_add(1, std::memory_order_relaxed);
    if (h >= 0 && h < 256)
      se_amRecvByHandler[h].fetch_add(1, std::memory_order_relaxed);
  }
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
#if CMK_SHRINK_EXPAND
  const bool se_restarting = _shrinkexpand_restarting;
#else
  const bool se_restarting = false;
#endif
#if CMK_SHRINK_EXPAND
  if (se_restarting && CmiMyNode() == 0)
    rescale_t_converserunpe_enter = rescale_wall_now();
#endif
  SE_PHASE("runpe:state");
  CmiInitState(rank);
#if CMK_SHRINK_EXPAND
  // Past every consumer of the flag; leave it clear so the next rescale sets
  // it afresh.
  _shrinkexpand_restarting = false;
#endif
  // init comm_backend
  if (!se_restarting)
    comm_backend::initThread(rank, CmiMyNodeSize());

  #if CMK_TASKQUEUE
  // init per-PE task queue
  CpvInitialize(TaskQueue, CsdTaskQueue);
  CpvAccess(CsdTaskQueue) = TaskQueueCreate();

  // init task queue work-stealing callbacks
  CmiTaskQueueInit();
  #endif

  // init things like cld module, ccs, etc
  SE_PHASE("runpe:cld");
  CldModuleInit(CmiMyArgv);

  CmiRegisterHandlerOnce(Cmi_exitHandler, CmiExitHandler);
  SE_PHASE("runpe:collectives");
  collectiveInit();
  // Cmi_multicastHandler = CmiRegisterHandler(CmiMulticastHandler);

  // A global barrier to ensure all global structs are initialized
  //printf("[DBG] pe %d rank %d: converseRunPe nodebarrier1 start\n", CmiMyPe(), rank); fflush(stdout);
  comm_backend::init_mempool();
  CmiNodeBarrier();
  if (rank == 0) {
#if CMK_SHRINK_EXPAND
    // Skipped after a membership change, for the reason given at the matching
    // barrier in ConverseInit: the backend's is a sequenced collective, and a
    // process that just joined cannot be on the same instance of it as the
    // ones already running. The coordinator barrier already synchronized them
    // all.
    if (!se_restarting && !se_joinedAsNewcomer)
#endif
    comm_backend::barrier();
  }
  //printf("[DBG] pe %d rank %d: converseRunPe nodebarrier2 start\n", CmiMyPe(), rank); fflush(stdout);
  CmiNodeBarrier();
  //printf("[DBG] pe %d rank %d: converseRunPe nodebarrier2 done\n", CmiMyPe(), rank); fflush(stdout);

  // Before CthInit: a migratable thread's stack comes out of an Isomalloc
  // context, so the global address range has to be negotiated first. The
  // negotiation is a node reduction, so this also has to be after
  // collectiveInit above.
  SE_PHASE("runpe:isomalloc");
  if (CmiIsomallocInitFn)
    CmiIsomallocInitFn(CmiMyArgv);

  // Before the scheduler runs anything: the reordering window is per PE, and
  // the flags that turn it on have to be consumed on every PE.
  CmiRandomizedQueueInit(CmiMyArgv);

  SE_PHASE("runpe:threads");
  CthInit(NULL);
  CthSchedInit();

  CpvInitialize(int, isHelperOn);
  CpvAccess(isHelperOn) = 0;

#if CMK_SHRINK_EXPAND
  if (rank == 0) signal(SIGUSR1, se_dumpState);
#endif

  // Must precede Cmi_startfn: Charm++ registers its CCS handlers (the
  // shrink/expand set_bitmap and realloc entry points among them) from group
  // constructors that run inside the start function, and CcsInit creates the
  // table they register into.
  if (CmiCcsInitFn)
    CmiCcsInitFn(CmiMyArgv);

  if (CmiTraceFn)
    CmiTraceFn(CmiMyArgv);

  /*Converse modes:
  * usched=0, initret/everReturn=0: normal mode, converse starts scheduler for you
  * usched=1, initret/everReturn=0: user-driven scheduling, user calls scheduler
  * in startfn, then exits
  * usched=1, initret/everReturn=1: ConverseInit returns without calling startfn
  * on rank 0, still calls startfn on other ranks (used by namd)
  */

  if(!everReturn)
  {
  #if CMK_SHRINK_EXPAND
    if (se_restarting && CmiMyNode() == 0)
      rescale_t_commoninit_done = rescale_wall_now();
#endif
    SE_PHASE("runpe:startfn");
    Cmi_startfn(CmiGetArgc(CmiMyArgv), CmiMyArgv);
    if (Cmi_usched == 0) {
      SE_PHASE("runpe:scheduler");
      CsdScheduler();
    }
    CmiFreeArgs(CmiMyArgv);
    //todo: add interoperate condition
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

//function to exit converse and terminate the program
//waits for all threads to call, then does cleanup on rank 0
void ConverseExit(int exitcode)
{
#if CMK_SHRINK_EXPAND
  // Reaching here with a rescale still armed means ConverseCleanup was never
  // called, or was called by a backend that could not carry the change out.
  // The teardown below is collective across the node and ends in exit(), so
  // running it would take the job down; say what happened instead.
  if (CmiRescalePending()) {
    CmiAbort("ConverseExit reached with a shrink/expand still pending: the "
             "membership change was never carried out");
  }
#endif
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
  // every thread performs its per-thread cleanup (exitThread). Finally,
  // rank 0 waits for all threads to finish exitThread before tearing down
  // the global comm backend and exiting the process.

  static std::atomic<int> barrier_done{0};
  static std::atomic<int> exitThread_done{0};

  if (CmiMyRank() == 0) {
    // participate in the global barrier (blocks until other nodes arrive)
    comm_backend::barrier();
    // let other local threads know barrier has completed
    barrier_done.store(1, std::memory_order_release);
  } else {
    // other threads help make progress until rank 0 finishes the barrier
    while (std::atomic_load_explicit(&barrier_done, std::memory_order_acquire) == 0) {
      comm_backend::progress();
    }
  }

  // Now every thread can clean up its thread-local comm state.
  comm_backend::exitThread();

  // signal we've finished exitThread()
  std::atomic_fetch_add_explicit(&exitThread_done, 1, std::memory_order_release);

  if (CmiMyRank() == 0) {
    // wait for all local threads to complete their per-thread cleanup. Use
    // progress() to avoid deadlock if any backend progress is needed.
    while (std::atomic_load_explicit(&exitThread_done, std::memory_order_acquire) != CmiMyNodeSize()) {
      comm_backend::progress();
    }

    // safe to tear down global comm backend and process-wide structures now
    comm_backend::exit();
    delete[] Cmi_queues;
    delete CmiNodeQueue;
    delete[] CmiHandlerTable;
    Cmi_queues = nullptr;
    CmiNodeQueue = nullptr;
    CmiHandlerTable = nullptr;
    exit(exitcode);
  } else {
    // Non-rank-0 threads block here indefinitely; rank 0 will terminate the
    // process once cleanup is done.
    while (true) {
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
  }
}

void CmiStartThreads() {

  // Create threads for ranks 1 and up, run rank 0 on main thread (like original Converse)
  for (int i = 1; i < Cmi_mynodesize; i++) {
    std::thread t(converseRunPe, i, 0); // everReturn is 0 for ranks > 0, meaning these ranks will call the start function and not return from ConverseInit
    t.detach();
  }

}

// argument form: ./prog +pe <N>
// TODO: this function need error checking
// TODO: the input parsing, cmi_arg parsing is not done/robust
void ConverseInit(int argc, char **argv, CmiStartFn fn, int usched,
                  int initret) {


  // Run size options. Exactly one of these may be given:
  //   +pe <N>  : total number of PEs across all processes
  //   +ppn <N> : number of PEs per process
  //   +p <N>   : same as +ppn, kept for backward compatibility with Converse
  // If none is given, we default to one PE per process.
  int totalPes = 0;      // value of +pe
  int pesPerProcess = 0; // value of +ppn or +p
  int plusPeSet = CmiGetArgInt(argv, "+pe", &totalPes);
  int plusPSet = CmiGetArgInt(argv, "+p", &pesPerProcess);
  int plusPPNSet = CmiGetArgInt(argv, "+ppn", &pesPerProcess);
  Cmi_argvcopy = CmiCopyArgs(argv); // init for tracing

#if CMK_SHRINK_EXPAND
  if (_shrinkexpand_restarting) {
    // Survivor path after the rescale longjmp. The comm backend has already
    // been reconfigured onto the new membership by ConverseCleanup, so it must
    // not be re-initialized; the node id and node count come from the view the
    // coordinator committed.
    Cmi_mynode = _shrinkexpand_my_node;
    Cmi_numnodes = _shrinkexpand_new_numnodes;
    if (Cmi_mynode == 0) rescale_t_lrtsinit_done = rescale_wall_now();
    // The wall-clock epoch must not advance. Application code and Charm++
    // internals such as the load balancer hold CmiWallTimer() readings taken
    // before the rescale and compare them against readings taken after;
    // resetting Cmi_startTime here makes the clock jump backwards by however
    // long the job has been running.
  } else
#endif
  {
    comm_backend::init(argv);
    Cmi_mynode = comm_backend::getMyNodeId();
    Cmi_numnodes = comm_backend::getNumNodes();

    // Register am handlers before the coordinator bootstrap below, not after.
    // A newcomer's speculative wireup sends from inside that bootstrap, and
    // with registration happening later it was sending with the initializer
    // value -1 as the handler index. Peers dispatched that out-of-bounds and
    // died, taking the job down whenever a newcomer registered. Registration
    // is CmiRegisterHandler-backed and must not repeat on a survivor restart,
    // or the index drifts away from the one newcomers compute; the order here
    // is identical for survivors and newcomers, so the indices agree.
#if CMK_SHRINK_EXPAND
    if (!_shrinkexpand_restarting) {
      g_amHandler = comm_backend::registerAmHandler(CommRemoteHandler);
      CmiRegisterRescaleFanoutHandler();
    }
#else
    g_amHandler = comm_backend::registerAmHandler(CommRemoteHandler);
#endif

#if CMK_SHRINK_EXPAND
    // Join the coordinator, if the launcher pointed us at one. It becomes the
    // authority on who is in the job from here on: this process publishes the
    // address peers need to reach it and receives everyone else's, so a later
    // membership change can be carried out without a second pass through the
    // backend's own bootstrap.
    //
    // An initial rank has already been wired up by that bootstrap and simply
    // confirms the membership. A newcomer starts as a job of one and is wired
    // into the running cluster here, once a commit admits it.
    {
      char *coordSpec = nullptr;
      CmiGetArgStringDesc(argv, "+coordinator", &coordSpec,
                          "host:port of the rescale coordinator");
      const int isNewcomer =
          CmiGetArgFlagDesc(argv, "+newcomer",
                            "join a running job rather than start one");
      if (coordSpec != nullptr) {
        std::string spec(coordSpec);
        size_t colon = spec.rfind(':');
        if (colon == std::string::npos) {
          fprintf(stderr, "Error: +coordinator wants host:port, got '%s'\n",
                  coordSpec);
          exit(1);
        }
        std::string host = spec.substr(0, colon);
        int coordPort = atoi(spec.c_str() + colon + 1);
        int newNode = Cmi_mynode, newNumNodes = Cmi_numnodes;
        if (!CmiRescaleCoordBootstrap(host.c_str(), coordPort, Cmi_mynode,
                                      Cmi_numnodes, isNewcomer, &newNode,
                                      &newNumNodes)) {
          fprintf(stderr,
                  "Error: could not join the coordinator at %s; either it is "
                  "not reachable or this communication backend cannot change "
                  "membership\n",
                  coordSpec);
          exit(1);
        }
        Cmi_mynode = newNode;
        Cmi_numnodes = newNumNodes;
        // A newcomer has already met the rest of the job at the coordinator's
        // barrier, inside the bootstrap. The backend barrier below would be a
        // second, different rendezvous that the processes already running are
        // never going to enter: they passed it on their own first init.
        se_joinedAsNewcomer = (isNewcomer != 0);
      }
    }
#endif

    if (!se_joinedAsNewcomer) comm_backend::barrier();
    Cmi_startTime = getCurrentTime();
  }
  RDMAInit(argv);
  // Validate the run size options. Every process runs the same checks, but only
  // global PE 0 (rank 0 of node 0, which is this thread) reports the failure.
  // All of these are fatal, so every process exits.
  const char *sizeArgError = nullptr;
  if (plusPeSet + plusPSet + plusPPNSet > 1)
    sizeArgError = "only one of +pe, +ppn and +p may be specified";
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
      fprintf(stderr, "Error: %s\n", sizeArgError);
    exit(1);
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

  if (Cmi_mynode == 0)
  {
    std::string processType = (Cmi_numnodes == 1) ? "process" : "processes";
    std::string peType = (Cmi_npes == 1) ? "PE" : "PEs";
    std::string ppnType = (Cmi_mynodesize == 1) ? "PE per process" : "PEs per process";
      printf("Reconverse> Starting Reconverse with %d %s, %d %s (1 PE = 1 thread), and %d %s\n",
           Cmi_numnodes, processType.c_str(), Cmi_npes, peType.c_str(), Cmi_mynodesize, ppnType.c_str());
  }
  Cmi_nodestart = Cmi_mynode * Cmi_mynodesize;

#if CMK_SHRINK_EXPAND
  // The rescale longjmp returns into charm_main on the process's main thread,
  // which is the thread running rank 0. Ranks 1 and up live on threads spawned
  // by CmiStartThreads and have no way to unwind to that landing point, so a
  // multi-PE-per-process job cannot take the no-restart path.
  if (Cmi_mynodesize != 1) {
    if (Cmi_mynode == 0)
      fprintf(stderr,
              "Error: shrink/expand requires one PE per process (+ppn 1); "
              "this job has %d PEs per process.\n",
              Cmi_mynodesize);
    exit(1);
  }
#endif

#ifdef RECONVERSE_ENABLE_CPU_AFFINITY
  CmiInitHwlocTopology();
#endif

  backend_poll_freq = 1; // default to poll every iteration
  CmiGetArgInt(argv, "+backend_poll_freq", &backend_poll_freq);
  if (backend_poll_freq < 1) backend_poll_freq = 1;
  backend_poll_thread = 1; // default to every thread
  CmiGetArgInt(argv, "+backend_poll_thread", &backend_poll_thread);
  if (backend_poll_thread < 1) backend_poll_thread = 1;

  Cmi_argv = argv;
  Cmi_startfn = fn;
  CharmLibInterOperate = 0;
  Cmi_usched = usched;
  Cmi_initret = initret;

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

  // allocate global arrays
#if CMK_SHRINK_EXPAND
  // Boot-once, for the reasons spelled out in CmiInitState: the queues and the
  // handler table hold live state and live handler indices across a rescale.
  if (!_shrinkexpand_restarting)
#endif
  {
    Cmi_queues = new ConverseQueue<void *> *[Cmi_mynodesize]();
    CmiHandlerTable = new std::vector<CmiHandlerInfo> *[Cmi_mynodesize]();
    CmiNodeQueue = new ConverseNodeQueue<void *>();

    _smp_mutex = CmiCreateLock();
    CmiMemLock_lock = CmiCreateLock();
  }

  // make sure the queues are allocated before PEs start sending messages around
#if CMK_SHRINK_EXPAND
  // Not after a membership change. The backend's barrier is a sequenced
  // collective: every process has to be on the same instance of it, and a
  // process that just joined has run none while the others have run many, so
  // it would wait for an instance they are already past. The coordinator
  // barrier stands in for it there, and it has the same meaning: everyone,
  // joiners included, has come through it before anyone sends.
  if (!_shrinkexpand_restarting && !se_joinedAsNewcomer)
#endif
  comm_backend::barrier();
  //if (Cmi_mynode == 0) { printf("[DBG] node 0: ConverseInit barrier done\n"); fflush(stdout); }

#if CMK_SHRINK_EXPAND
  if (_shrinkexpand_restarting) {
    // No threads to start: shrink/expand runs one PE per process, and rank 0
    // is this very thread. converseRunPe clears the flag once it is past the
    // state initialization that consults it.
    converseRunPe(0, Cmi_initret);
    return;
  }
#endif

  //launch threads on rank 1+
  CmiStartThreads();
  //run rank 0 on main thread
  converseRunPe(0, Cmi_initret);
}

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
  //
  // Boot-once state, not re-created on a shrink/expand survivor restart.
  //
  // The message queue must survive because peers that finish their restart
  // first start sending immediately: readonly and group data, the resume
  // callback, location updates. Those land in this PE's queue while it is
  // still reinitializing, and replacing the queue would drop them silently.
  //
  // The handler table must survive because every handler index recorded
  // before the rescale, including every CmiAssignOnce'd one, is an index into
  // it. Newcomers register in the same deterministic order and land on the
  // same slots as the survivors' original registration, so preserving the
  // original table is what keeps handler indices consistent across the
  // cluster. Wiping it here would leave survivors resolving indices into an
  // empty table and newcomers dispatching into the wrong slot.
  if (Cmi_queues[Cmi_myrank] == nullptr)
    Cmi_queues[Cmi_myrank] = new ConverseQueue<void *>();
  if (CmiHandlerTable[Cmi_myrank] == nullptr) {
    CmiHandlerTable[Cmi_myrank] = new std::vector<CmiHandlerInfo>();
    // Slot 0 is reserved and never handed out, so a handler-index variable
    // still holding zero is known not to have been registered yet. Converse
    // does the same, and the register-once guards below rely on it.
    CmiHandlerTable[Cmi_myrank]->push_back({CmiHandlerReservedSlot, nullptr});
  }

  // random
  CrnInit();
  CpvInitialize(std::vector<NcpyOperationInfo *>,
                newZCPupGets); // Check if this is necessary
  CpvInitialize(int, interopExitFlag);
  CpvAccess(interopExitFlag) = 0;
  if(rank == 0) CmiMemoryIs_flag |= CMI_MEMORY_IS_OS;
  #ifdef CMK_USE_SHMEM
  CsvInitialize(CmiIpcManager*, coreIpcManager_);
  CsvAccess(coreIpcManager_) = nullptr;
  #endif
  // These register handlers, so they run on every pass: skipping them on a
  // restart would shift every later handler index away from the one the rest
  // of the cluster computes. CpvInitialize is init-once per thread, so the
  // state they hang off survives the re-run.
  CmiOnesidedDirectInit();
  CmiPersistentInit();
  CcdModuleInit();

  // The scheduler queues are boot-once for the same reason as the message
  // queue above: peers that finish restarting first enqueue into them while
  // this PE is still on its way back up.
  CpvInitialize(Queue, CsdSchedQueue);
  if (CpvAccess(CsdSchedQueue) == NULL) {
    CpvAccess(CsdSchedQueue) = (Queue)malloc(sizeof(QueueImpl));
    QueueInit(CpvAccess(CsdSchedQueue));
  }
  CsvInitialize(Queue, CsdNodeQueue);
  if (CmiMyRank() == 0 && CsvAccess(CsdNodeQueue) == NULL) {
    CsvAccess(CsdNodeQueueLock) = CmiCreateLock();
    CsvAccess(CsdNodeQueue) = (Queue)malloc(sizeof(QueueImpl));
    QueueInit(CsvAccess(CsdNodeQueue));
  }
  CmiNodeBarrier();
}

ConverseQueue<void *> *CmiGetQueue(int rank) { return Cmi_queues[rank]; }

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
  if (n >= CmiGetHandlerTable()->size()) {
    CmiGetHandlerTable()->resize(n + 1);
  }
  CmiGetHandlerTable()->at(n) = newEntry;
}

void CmiNumberHandlerEx(int n, CmiHandlerEx h, void *userPtr) {
  CmiHandlerInfo newEntry;
  newEntry.exhdlr = h;
  newEntry.userPtr = userPtr;
  if (n >= CmiGetHandlerTable()->size()) {
    CmiGetHandlerTable()->resize(n + 1);
  }
  CmiGetHandlerTable()->at(n) = newEntry;
}

void CmiPushPE(int destRank, int messageSize, void *msg) {
  int rank = destRank;
  CmiAssertMsg(
      rank >= 0 && rank < Cmi_mynodesize,
      "CmiPushPE(myPe: %d, destPe: %d, nodeSize: %d): rank out of range",
      CmiMyPe(), destRank, Cmi_mynodesize);
  Cmi_queues[rank]->push(msg);
}

void CmiPushPE(int destRank, void *msg) {
  CmiMessageHeader *header = static_cast<CmiMessageHeader *>(msg);
  int messageSize = header->messageSize;
  CmiPushPE(destRank, messageSize, msg);
}

void CmiPushNode(void *msg) {
  CmiNodeQueue->push(msg);
}

/* Best-effort call stack, for diagnostics. Skips the innermost nSkip frames
   plus this function itself, so a caller passing 1 gets its own caller first.
   Prints nothing where the platform has no unwinder. */
void CmiPrintStackTrace(int nSkip) {
#if CMK_HAS_EXECINFO_H
  void *frames[64];
  const int n = backtrace(frames, (int)(sizeof(frames) / sizeof(frames[0])));
  const int skip = nSkip + 1;
  if (n <= skip) return;
  char **names = backtrace_symbols(frames + skip, n - skip);
  if (names == NULL) {
    backtrace_symbols_fd(frames + skip, n - skip, fileno(stdout));
    return;
  }
  for (int i = 0; i < n - skip; i++)
    CmiPrintf("  [%d] %s\n", i, names[i]);
  free(names);
#endif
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
  CmiMessageHeader *h = (CmiMessageHeader *)msg;
  h->handlerId = 0;
  h->destPE = CmiMessageDestPENode;
  h->messageSize = size;
  h->collectiveMetaInfo = 0;
  h->swapHandlerId = 0;
  h->nokeep = false;
  h->zcMsgType = CMK_REG_NO_ZC_MSG;
}

void *CmiAlloc(int size) {
  if (size <= 0) {
    CmiPrintf("CmiAlloc: size <= 0\n");
    return nullptr;
  }
  //CmiPrintf("CmiAlloc: Allocating size = %d\n", size);
  // comm_backend::malloc returns a pointer to where CmiChunkHeader should be placed
  // Layout after malloc: [mempool_header][CmiChunkHeader][user space]
  //                                       ^ptr returned
  void* res = comm_backend::malloc(size, sizeof(CmiChunkHeader));
  char* ptr = (char*)res + sizeof(CmiChunkHeader);

  if (size >= CmiMsgHeaderSizeBytes) {
    // Set zcMsgType in the converse message header to CMK_REG_NO_ZC_MSG
    CMI_ZC_MSGTYPE((void *)ptr) = CMK_REG_NO_ZC_MSG;
    CMI_MSG_NOKEEP((void *)ptr) = 0;
  }

  REFFIELDSET(ptr, 1);
  SIZEFIELD(ptr) = size;
  //CmiPrintf("Allocated CmiChunkHeader at %p, user ptr = %p\n", res, res + sizeof(CmiChunkHeader));
  // Return pointer to user data (after CmiChunkHeader)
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

  // Persistent receive buffers carry a reference count biased above
  // CMK_PERSISTENT_REFBASE. They belong to their channel, not to the
  // allocator, so releasing the last reference hands the buffer back to its
  // sender instead of freeing memory.
  if (refCount > CMK_PERSISTENT_REFBASE) {
    if (refCount == CMK_PERSISTENT_REFBASE + 1)
      CmiPersistentReleaseBuffer(parentBlk);
    return;
  }

  // TODO: does this make sense??
  // if(refCount==0) /* Logic error: reference count shouldn't already have been
  // zero */
  //   CmiAbort("CmiFree reference count was zero-- is this a duplicate free?");

  if (refCount == 1) {
  #ifdef CMK_USE_SHMEM
    // we should only free _our_ IPC blocks -- so calling CmiFree on
    // an IPC block issued by another process will cause a bad free!
    // (note -- this would only occur if you alloc an ipc block then
    //          decide not to send it; that should be avoided! )
    // NOTE: this must only happen once the last reference drops --
    // recycling the block into the shared free list while other
    // references remain lets two senders allocate the same block.
    CmiIpcBlock* ipc;
    auto* manager = CsvAccess(coreIpcManager_);
    if (msg && (ipc = CmiIsIpcBlock(manager, BLKSTART(msg), CmiMyNode()))) {
      CmiFreeIpcBlock(manager, ipc);
      return;
    }
  #endif

    //free(BLKSTART(parentBlk));
    comm_backend::free(parentBlk);
  }
  
}

int CmiGetReference(void *blk) { return REFFIELD(CmiAllocFindEnclosing(blk)); }

void CmiReference(void *blk) { REFFIELDINC(CmiAllocFindEnclosing(blk)); }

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
  CmiMessageHeader *header = static_cast<CmiMessageHeader *>(msg);

  header->destPE = destPE;
  int destNode = CmiNodeOf(destPE);

  if (destNode >= Cmi_numnodes || destNode < 0) {
    CmiAbort("Destnode %d out of range %d\n", destPE, Cmi_numnodes);
  }

  if (CmiMyNode() == destNode) {
    CmiPushPE(CmiRankOf(destPE), messageSize, msg);
  } else {
    SE_COUNT_SEND(destNode, header->handlerId);
  comm_backend::issueAm(destNode, msg, messageSize, MRFIELD(msg),
                          CommLocalHandler, g_amHandler,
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
  int destNode = CmiGetNodeGlobal(CmiNodeOf(globalDestPE), partition);
  SE_COUNT_SEND(destNode, header->handlerId);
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

int CmiRegisterHandler(CmiHandler h) {
  // add handler to vector
  std::vector<CmiHandlerInfo> *handlerVector = CmiGetHandlerTable();

  handlerVector->push_back({h, nullptr});
  return handlerVector->size() - 1;
}

int CmiRegisterHandlerEx(CmiHandlerEx h, void *userPtr) {
  // add handler to vector
  std::vector<CmiHandlerInfo> *handlerVector = CmiGetHandlerTable();

  CmiHandlerInfo newEntry;
  newEntry.exhdlr = h;
  newEntry.userPtr = userPtr;

  handlerVector->push_back(newEntry);
  return handlerVector->size() - 1;
}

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
  unsigned int oldValue = __atomic_fetch_sub(dteMsg->counter, 1, __ATOMIC_SEQ_CST);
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
  __atomic_store_n(dteMsg->counter, newCount, __ATOMIC_SEQ_CST);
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
#if CMK_SHRINK_EXPAND
  // Truly assign-once across the whole process lifetime, not just per init
  // pass. A survivor re-runs the registration sequence after the rescale
  // longjmp and would otherwise overwrite the slot recorded on its first
  // init. Chares and in-flight messages still reference that original slot,
  // and a newcomer joining the cluster registers in the same deterministic
  // order and lands on the same slot, so preserving the survivor's original
  // value is exactly what keeps handler indices resolvable cluster-wide.
  // Without this the survivor's index drifts to the latest re-registration
  // while the newcomer's matches the original, and the newcomer dispatches
  // out of bounds. Slot 0 is the reserved zero handler, so a real target is
  // non-zero only after a successful prior call.
  if (CmiMyRank() == 0 && *variable == 0) {
    *variable = value;
  }
#else
  if (CmiMyRank() == 0) {
    *variable = value;
  }
#endif
  CmiNodeAllBarrier();
}

// status default is 0
void CsdExitScheduler() { CmiGetState()->stopFlag = 1; }

void CmiExitHandler(void *msg) {
  int status = static_cast<CmiExitMsg *>(msg)->status;

  if (status == 1)
    abort();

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
  CmiMessageHeader *header = static_cast<CmiMessageHeader *>(msg);

  header->destPE = CmiMessageDestPENode;

  if (destNode >= Cmi_numnodes || destNode < 0) {
    CmiAbort("Destnode %d out of range %d\n", destNode, Cmi_numnodes);
  }

  if (CmiMyNode() == destNode) {
    CmiNodeQueue->push(msg);
  } else {
    SE_COUNT_SEND(destNode, header->handlerId);
  comm_backend::issueAm(destNode, msg, size, MRFIELD(msg),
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
  SE_COUNT_SEND(globalDestNode, header->handlerId);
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

void CmiSetHandler(void *msg, int handlerId) {
  CmiMessageHeader *header = (CmiMessageHeader *)msg;
  header->handlerId = handlerId;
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
  // process event
  CmiMessageHeader *header = (CmiMessageHeader *)msg;
  int handler = header->handlerId;
  int size = header->messageSize;

  // call handler (takes in pointer to whole message)

  CmiCallHandler(handler, msg);
}
int CmiPrintf(const char *format, ...) {
  va_list args;
  va_start(args, format);

  // Call the actual printf function
  vprintf(format, args);

  va_end(args);
  // Flush before returning. Runtime output is diagnostic, and a job that
  // hangs or aborts never returns to flush on its own, so anything still
  // buffered is lost precisely when it is most needed: the last lines before
  // a hang are the ones that say where it stopped. These prints are rare
  // enough that the syscall does not matter.
  fflush(stdout);
  return 0;
}

double getCurrentTime() {
  struct timespec ts;
  clock_gettime(CLOCK_REALTIME, &ts);
  return ts.tv_sec + ts.tv_nsec / 1e9;
}

// TODO: implement timer
double CmiWallTimer() { return getCurrentTime() - Cmi_startTime; }

double CmiStartTimer() { return 0.0; }

double CmiInitTime(void) { return Cmi_startTime; }

int CmiTimerAbsolute() {
  // Reconverse FIXME: The purpose of this function is unclear
  return 0;
}

void CmiAbortHelper(const char *source, const char *message,
                    const char *suggestion, int tellDebugger,
                    int framesToSkip) {
  // Written straight to stderr and flushed, not through CmiPrintf. The caller
  // is about to call abort(), which discards whatever is sitting in stdout's
  // buffer, so a message printed the usual way never reaches anyone: the job
  // dies leaving only a core file and an exit status. That has cost enough
  // debugging time to be worth the direct write.
  fprintf(stderr,
          "------- Processor %d Exiting: %s ------\nReason: %s\n",
          CmiMyPe(), source, message);
  if (suggestion) fprintf(stderr, "Suggestion: %s\n", suggestion);
  fflush(stderr);
  fflush(stdout);
}

void CmiAbort(const char *format, ...) {
  char newmsg[256];
  va_list args;
  va_start(args, format);
  vsnprintf(newmsg, sizeof(newmsg), format, args);
  va_end(args);
  CmiAbortHelper("Called CmiAbort", newmsg, NULL, 1, 0);

  CmiExitHelper(1);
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

int CmiError(const char *format, ...) {
  int ret;
  {
    va_list args;
    va_start(args, format);
    {
      ret = vfprintf(stderr, format, args);
      fflush(stderr); /* stderr is always flushed */
    }
    va_end(args);
  }
  return ret;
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

// empty function to satisfy charm
void CommunicationServerThread(int sleepTime) {}

// start and stop interop schedulers

void StartInteropScheduler() {
  CsdScheduler(-1);
  CmiNodeAllBarrier();
}

void StopInteropScheduler() { CpvAccess(interopExitFlag) = 1; }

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
  if (CMI_MSG_NOKEEP(msg)) {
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
}

// Since we are not implementing converse level seed balancers yet
void LBTopoInit() {}

int CmiDeliverMsgs(int maxmsgs)
{
  return CsdScheduler(maxmsgs);
}
