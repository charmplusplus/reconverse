// functions declarations internal to converse

#ifndef CONVCORE_H
#define CONVCORE_H

#include <atomic>
#include <cstdlib>
#include <cstring>
#include <vector>
#ifdef _WIN32
#include <malloc.h>
#endif
#include "converse.h"
#include "converse_config.h"
#include "queue.h"
#include "comm_backend/comm_backend.h"
#include "comm_backend/comm_backend_internal.h"

typedef struct GroupDef_s {
  CmiMessageHeader core;
  struct GroupDef_s *next;
  CmiGroup group;
  int npes;
  int pes[1];
} *GroupDef;

#define GROUPTAB_SIZE 101

//debug
#define  DEBUGF(...)    //CmiPrintf(__VA_ARGS__)

void CmiStartThreads(char **argv);
// Installs the fatal-signal stack-trace handlers unless +truecrash is given.
void CmiInitCrashHandlers(char **argv);
// The std::terminate handler CmiInitCrashHandlers installs, on the calling
// thread too (MSVC keeps one per thread); nothing under +truecrash.
void CmiInstallThreadTerminateHandler();
// Called in a catch block: the terminate handler's CmiAbort with the caught
// exception's text, or std::terminate under +truecrash.
void CmiAbortCaughtException();
// Gives back the std::terminate handler that was there before Converse's
// (an interop program's, at ConverseInteropFinalize).
void CmiRestoreTerminateHandler();
// Stores up to max return addresses of the calling thread's stack, skipping
// nSkip innermost frames besides its own; returns how many it stored.
int CmiCaptureStack(void **frames, int max, int nSkip);
// Prints frames from CmiCaptureStack to stderr, one per line, as
// CmiPrintStackTrace does.
void CmiPrintStack(void *const *frames, int n);
// Duplicate-free checks, on in error-checking builds
// (doc/internals/message-free-checks.md; the code is around CmiFree).
#ifndef CMI_MSG_FREE_CHECKS
#define CMI_MSG_FREE_CHECKS 0
#endif
#if CMI_MSG_FREE_CHECKS
// The reference count CmiFree leaves in a block it freed: positive and below
// CMK_PERSISTENT_REFBASE, so neither a nested message nor a persistent buffer.
#define CMI_FREED_REFCOUNT 0x3F0FF0F0
// Aborts with "<what> <msg> (freed earlier...)"; blk is msg's enclosing block.
[[noreturn]] void CmiFreedAbort(void *blk, void *msg, const char *what);
// Aborts if msg's own header carries the mark. Only for a buffer known to
// come from CmiAlloc: it reads the header in front of msg.
#define CMI_CHECK_NOT_FREED(msg, what)                                         \
  do {                                                                         \
    if (REFFIELD(msg) == CMI_FREED_REFCOUNT) CmiFreedAbort(msg, msg, what);    \
  } while (0)
#else
#define CMI_CHECK_NOT_FREED(msg, what) ((void)0)
#endif
// bytes bytes aligned to align, a power of two; aborts naming what if the
// allocation fails. Free with alignedFree.
inline void *alignedAlloc(size_t align, size_t bytes, const char *what) {
  void *p = nullptr;
#ifdef _WIN32
  p = _aligned_malloc(bytes, align);
#else
  if (posix_memalign(&p, align, bytes) != 0) p = nullptr;
#endif
  if (p == nullptr)
    CmiAbort("%s: could not allocate %zu bytes\n", what, bytes);
  return p;
}

inline void alignedFree(void *p) {
#ifdef _WIN32
  _aligned_free(p);
#else
  free(p);
#endif
}

// Registers the Cfuture store handler; runs on every PE (futures.cpp).
void CfutureModuleInit(void);
void converseRunPe(int rank, int everReturn);
void collectiveInit(void);

// HANDLERS
// TODO: what is CmiHandlerEx in old converse?

void CmiCallHandler(int handlerId, void *msg);
void CmiBcastHandler(void *msg);
void CmiFanoutHandler(void *msg);
void CmiNodeBcastHandler(void *msg);
void CmiExitHandler(void *msg);
void CmiGroupHandler(void *msg);
void CmiReduceHandler(void *msg);

typedef struct HandlerInfo {
  union{
    CmiHandler hdlr; // handler function
    CmiHandlerEx exhdlr; // handler function with user pointer
  };
  void *userPtr; // does this point to the mesage data itself
} CmiHandlerInfo;

std::vector<CmiHandlerInfo> *CmiGetHandlerTable();

typedef struct State {
  int pe = 0;
  int rank = 0;
  int node = 0;
  ConverseQueue<void *> *queue = nullptr;
  int stopFlag = 0;
} CmiState;

// +backend_poll_freq: how often to make network progress, as a RATE -- the
// larger the number, the more often progress is polled. (It used to be a
// period, where larger meant less often.) The registered scheduler passes it
// straight through as pollProgress's weight in the slot table; the old
// scheduler turns it back into a loop period, saturating at once per
// iteration, which is as often as that loop can poll. The default gives
// progress a little over half the slot table. Whatever the weight, the
// registered scheduler stops polling for the rest of a sweep once a poll
// comes back empty, so an idle sweep polls at most once.
#define BACKEND_POLL_FREQ_DEFAULT 64
extern int backend_poll_freq;
extern int thread_queue_max;
extern bool thread_queue_per_producer;
extern int node_queue_max; // node messages in a row before local work gets a turn (both schedulers)
extern int backend_poll_thread; // every backend_poll_thread threads will call progress
// Ends this process with status 1 during startup: the backend, then the exit
// hook with 1 (convcore.cpp).
void CmiStartupExit(void);
// A job of one process starts the network backend too: others may join it, or
// it joins another job.
extern bool _Cmi_rescaleKeepNetwork;
#if CMK_SHRINK_EXPAND
// This run may rescale. Set by ConverseInitRescalable.
extern bool _Cmi_rescalable;
// Handler-table replay on a survivor pass (convcore.cpp).
void CmiHandlerCheckStartupReplay(void);
// Handlers of this PE that the first pass's start function did not register.
int CmiRescaleLateHandlerCount(void);
void CmiCheckNumberedHandler(int n);
void CmiRescaleSaveStart(char **argv);
// This PE's start function has returned on the current pass (convcore.cpp).
extern thread_local bool _Cmi_startFnReturned;
// The last rescale changed the membership.
extern bool _Cmi_rescaleMembershipChanged;
// Processes that join (rescale.cpp): their options, read first in ConverseInit,
// which goes on with the arguments returned, and what follows the first pass's
// start function.
char **CmiRescaleJoinOptions(char **argv);
void CmiRescaleStarted(void);
// conv-topology.cpp
void CmiRescaleGatherTopology(void);
// In a process that has joined: binds it by its +pemap, if it has one.
void CmiRescaleBindJoined(void);
void CmiReductionsSetPointState(long peCounter, long nodeCounter,
                                long requestCounter);
// Exit against the rescale point (convcore.cpp, rescale.cpp).
extern std::atomic<bool> _Cmi_exitStarted;
void CmiRescaleExitVote(void);
// Startup refusals of a rescalable run (rescale.cpp); each exits every
// process with status 1 if CmiRescaleRefusal() gives a reason.
void CmiRescaleStartupRefusal(char **argv);
void CmiRescaleRefuseAtStartup(void);
void CmiRescaleRefusePool(void);
// The Ccd callbacks running on this PE, nested ones included (conv-conds.cpp).
int CcdCallbackDepth(void);
// The rescale point's message counts (convcore.cpp) and reduction state
// (collectives.cpp).
void CmiRescaleAmCounts(long *sent, long *arrived);
void CmiRescaleCountAmSent(void);
void CmiRescaleCountAmArrived(void);
void CmiRescaleSubtractAmCounts(long sent, long arrived);
// This PE's scheduler queues that hold a message, its node's included
// (convcore.cpp).
int CmiRescaleNonemptyQueues(void);
// A process that left the job at the rescale point: ends Converse here without
// waiting for the others, and returns (convcore.cpp).
void CmiRescaleLeave(void);
// Ends this process because another one of the job, of another launch, has
// ended; its launcher ends the rest of its launch. For any thread.
[[noreturn]] void CmiAbortWithJob(const char *reason);
// Sets this process's place in the job after a membership change
// (convcore.cpp).
void CmiRescaleSetNodes(int myNode, int numNodes);
void CmiReductionsPointState(long *openPe, long *openNode, long *peCounter,
                             long *nodeCounter, long *requestCounter);
#endif

// Priority of the message QueueTop would return (smaller runs first), or
// LLONG_MAX when the queue is empty. queueing.cpp.
long long QueueTopPriority(Queue q);

// state relevant functionality
CmiState *CmiGetState(void);
void CmiInitState(int pe);
ConverseQueue<void *> *CmiGetQueue(int pe);
// per-PE urgent queue (CmiSyncSendAndFreeUrgent); every scheduler loop
// serves it before its other sources
ConverseQueue<void *> *CmiGetUrgentQueue(int pe);
void CrnInit(void);
void CmiPushPE(int destRank, int messageSize, void *msg);

// Shared-memory IPC between processes on one host. CmiIpcCliInit consumes
// +ipc/+noipc/+ipcmode on every PE and sets the run's mode; CmiIpcStartup
// then builds the pool, and does not return until every process on this host
// can reach every other's. Both run from converseRunPe, before the user's
// start function.
void CmiIpcCliInit(char **argv);
void CmiIpcStartup(void);
int CmiIpcRequested(void);
// Whether the pool runs on xpmem (+ipcmode xpmem, in a build with it).
bool CmiIpcUsesXpmem(void);
// With xpmem: maps the pages holding [addr, addr + bytes) of host peer
// node's address space into this process (xpmem_attach, through the access
// id of the segment the pool exported). Returns this process's address of
// addr and sets *attachment for CmiIpcXpmemDetach; null without xpmem, when
// the pool holds no access id for node, or when xpmem_attach refuses (only
// this last sets errno). Thread-safe.
void *CmiIpcXpmemAttach(int node, uintptr_t addr, size_t bytes,
                        void **attachment);
void CmiIpcXpmemDetach(void *attachment);

// CmiSyncSendAndFree without the CmiUsePersistentHandle() detour, used by the
// persistent module itself for its setup, notification, and credit messages.
void CmiSyncSendAndFreeNoPersistent(int destPE, int messageSize, void *msg);

//queue reg init
void CmiQueueRegisterInit(void);
void CmiQueueRegisterInitThread(void); 

// node queue
ConverseNodeQueue<void *> *CmiGetNodeQueue();

// idle
bool CmiGetIdle();
void CmiSetIdle(bool idle);
double CmiGetIdleTime();
void CmiSetIdleTime(double time);

// cpu affinity
typedef struct {
  int num_pus;
  int num_cores;
  int num_sockets;

  int total_num_pus;
} CmiHwlocTopology;

extern CmiHwlocTopology CmiHwlocTopologyLocal;

extern void CmiInitHwlocTopology(void);
extern int CmiSetCPUAffinity(int);

// Which CPUs the process was started on, for grouping the processes of a host
// by binding (reconverse#347). The fingerprint is 0 for a process that may use
// every CPU of its host, and otherwise a 32-bit hash of its CPUs, equal on two
// processes of one host started on the same CPUs. A process's group is the
// same for the processes of its host with the same fingerprint, or -1 when the
// CPU topology gather has not run.
extern unsigned int CmiStartBindingFingerprint(void);
extern int CmiStartBindingGroup(int node);

// REDUCTION RELATED FUNCTIONS/DEFINITIONS

#define CMI_REDUCTION_ID_MULTIPLIER 4

static_assert(std::is_same<CmiReductionID,
                           decltype(CmiMessageHeader::collectiveMetaInfo)>::value,
              "CmiReductionID (converse.h) rides in the header's collectiveMetaInfo");
// The node a broadcast originated from. The spanning tree is rooted there, so
// intermediate nodes need it to work out their position in the tree.
using CmiBroadcastRoot =
    decltype(CmiMessageHeader::collectiveMetaInfo); // needs to match header
typedef struct {
  CmiReductionID ReductionID; // ID associated with the reduction. Different
                              // reductions will correspond to different IDs
  int numChildren; // number of child PEs/chares in the spanning tree for the
                   // reduction
  int messagesReceived;  // used to keep track of how many contributions have
                         // been received from child chares
  bool localContributed; // flag to indicate if the local PE/chare has
                         // contributed to the reduction
  void *localbuffer;     // local buffer to store the data
  int localbufferSize;   // size of the local buffer
  void **remotebuffer;   // remote buffer to store the data
  int parent;            // parent PE in the spanning tree
  struct {
    CmiHandler desthandler; // the handler that will process the final result of
                            // the reduction
    CmiReduceMergeFn mergefn; // function used to combine partial results from
                              // different PEs into a single result
  } ops;
} CmiReduction;

typedef struct {
  // in non-SMP, node reduction is equivalent to PE reduction
  // Reconverse assumes SMP, use a node lock

  CmiNodeLock lock;

  CmiReduction *red;
} CmiNodeReduction;

CpvStaticDeclare(CmiReductionID, _reduction_counter);
CpvStaticDeclare(CmiReductionID, _reduction_request_counter);
CpvStaticDeclare(CmiReduction **,
                 _reduction_info); // an array of pointers to reduction structs

// atomics used here to support SMP
using CmiNodeReductionID = std::atomic<CmiReductionID>;

CsvStaticDeclare(CmiNodeReductionID, _node_reduction_counter);
CsvStaticDeclare(
    CmiNodeReduction *,
    _node_reduction_info); // an array of pointers to reduction structs

void CmiReductionsInit(void);

// helper function to get the next reduction ID
CmiReductionID CmiGetNextReductionID();

// helper function to get the index into the reduction table for a specific
// reduction ID
unsigned CmiGetReductionIndex(CmiReductionID id);

static CmiReduction *CmiGetCreateReduction(CmiReductionID id);
static void CmiClearReduction(CmiReductionID id);
static void CmiClearNodeReduction(CmiReductionID id);

void CmiInternalReduce(void *msg, int size, CmiReduceMergeFn mergeFn,
                       CmiReduction *red);
void CmiSendReduce(CmiReduction *red);

// internal node reduction functions

CmiReductionID CmiGetNextNodeReductionID();
static CmiReduction *CmiGetCreateNodeReduction(CmiReductionID id);
void CmiInternalNodeReduce(void *msg, int size, CmiReduceMergeFn mergeFn,
                           CmiReduction *red);
void CmiSendNodeReduce(CmiReduction *red);
void CmiNodeReduceHandler(void *msg);

// helpers to get and set red ID in a message
CmiReductionID CmiGetRedID(void *msg);
void CmiSetRedID(void *msg, CmiReductionID redID);

// helpers for broadcast
void CmiSetBcastRoot(void *msg, CmiBroadcastRoot root);
CmiBroadcastRoot CmiGetBcastRoot(void *msg);

// helpers for RDMA
void RDMAInit(char **argv);

// Regions and counters (conv-region.cpp): the node part in ConverseInit
// before the PE threads start, the PE part on each PE before the user's code.
void CmiRegionNodeInit(char **argv);
void CmiRegionPeInit(void);
// The heads of this process's fired lists (conv-region-shm.cpp), one cache
// line per rank in its shared counter area; null in a process without the
// area. A host peer pushes a counter it completed there, and
// CmiSchedulerPollIpc hands the owner PE's to CmiRegionTakeFired, which
// queues their messages (persistent-family design 5.3).
extern std::atomic<char *> CmiRegionFiredHeads;
int CmiRegionTakeFired(void);
// Device regions (conv-region-device.cpp): records the completion of the
// PE's open batch of device copies and polls the device operations'
// completions; true if any ran. False at once while the PE has no device
// copies outstanding.
bool CmiRegionDevicePoll(void);

#endif
