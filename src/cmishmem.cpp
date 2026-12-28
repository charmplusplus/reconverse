// Shared-memory IPC pool: message passing between processes that share a
// host, bypassing the network backend entirely.
//
// This file holds everything that does not depend on how a peer's pool is
// mapped -- the block allocator, the send/receive queues, argument parsing,
// startup and the counters -- and includes the backends that do. Keeping
// them in one translation unit is deliberate: the sleeper list, the manager
// registry and the Cpv/Csv state below are shared by every backend, and
// CsvStaticDeclare is a plain file-static.
#include "cmi-shmem-common.h"
#include "converse_config.h"

#include <algorithm>
#include <cstring>

#define CMI_DEST_RANK(msg) ((CmiMsgHeaderBasic*)msg)->destPE

// ---------------------------------------------------------------------------
// state shared by the backends
// ---------------------------------------------------------------------------

// which backend this run settled on, and whether it is usable yet
CsvStaticDeclare(int, ipcMode_);
// requested on the command line but not yet bootstrapped
CsvStaticDeclare(int, ipcRequested_);
CpvStaticDeclare(int, ipcInitDone_);
CpvStaticDeclare(long, ipcSent_);
CpvStaticDeclare(long, ipcRecvd_);
// sends that found the destination's segment full (CmiIpcPoolFullSends)
CpvStaticDeclare(long, ipcPoolFull_);
// whether this process has printed the notice for a full segment
static std::atomic<bool> ipcPoolFullNoticed_{false};
// Nesting depth of CmiIpcBeginNetworkOnly(): while it is nonzero this PE's
// sends stay on the backend, so they cannot overtake a network operation the
// caller already has in flight.
CpvStaticDeclare(int, ipcNetworkOnly_);

static void awakenSleepers_(void) {
  auto& current_sleepers = CsvAccess(sleepers);
  for (std::size_t i = 0; i < current_sleepers.size(); i++) {
    auto& th = current_sleepers[i];
    // A PE that asked for the pool without a thread to park (reconverse's own
    // startup, and Charm++'s communication thread) leaves a null here.
    if (th == nullptr) continue;
    if ((int)i == CmiMyRank()) {
      CthAwaken(th);
    } else {
      auto* token = CthGetToken(th);
      CmiSetHandler(token, CpvAccess(CthResumeNormalThreadIdx));
      CmiPushPE(i, token);
    }
    th = nullptr;
  }
}

// Called by a backend once every peer segment on this host is mapped. Records
// which logical nodes those peers are -- the send path tests that one array
// instead of walking the topology -- and publishes the pool.
static void finishSetup_(CmiIpcManager* meta) {
  int* pes;
  int nPes;
  CmiGetPesOnPhysicalNode(CmiPhysicalNodeID(CmiMyPe()), &pes, &nPes);
  const int nSize = CmiMyNodeSize();
  const int nProcs = nPes / nSize;
  meta->nPeers = nProcs;
  for (int i = 0; i < nProcs; i++) {
    const int proc = CmiNodeOf(pes[i * nSize]);
    if (proc < 0 || proc >= (int)meta->peers.size()) continue;
    meta->hostProc[proc] = i;
    if (proc != meta->mine) meta->peers[proc] = 1;
  }
  // Each PE's index among the host's PEs names its free lists in every
  // peer's segment, and each rank has one receive queue in its own. A
  // process alone on its host never uses either, so the limits do not apply
  // to it (and the receive path skips the pool, see hasPeers_).
  CmiEnforceMsg(nProcs <= 1 || (nSize <= kMaxIpcRanks && nPes <= kMaxIpcHostPes),
                "shared-memory pool: %d PEs per process and %d per host; at "
                "most %d and %d are supported (kMaxIpcRanks, kMaxIpcHostPes)",
                nSize, nPes, kMaxIpcRanks, kMaxIpcHostPes);
  for (int r = 0; r < nSize; r++) {
    const int pe = CmiNodeFirst(meta->mine) + r;
    auto& st = meta->pe[r];
    st.hostIdx = (int)(std::find(pes, pes + nPes, pe) - pes);
    CmiEnforceMsg(st.hostIdx < nPes, "shared-memory pool: PE %d is not on its "
                  "own host's PE list", pe);
    st.cache.resize(nProcs);
    for (auto& c : st.cache) c.fill(cmi::ipc::max);
    st.inbox.reserve(256);
  }
  meta->ready.store(true, std::memory_order_release);
}

#ifndef _WIN32
// The manager this process registered under key (1-based).
static CmiIpcManager* registeredManager_(std::size_t key);
#endif

// No backend on Windows: reconverse runs a single process there, so the pool
// would never have a peer. +ipc stops in CmiIpcStartup for a single-process
// job, and CmiMakeIpcManager refuses below.
#ifndef _WIN32
#include "cmishm.cpp"
#endif
#if CMK_HAS_XPMEM
#include "cmixpmem.cpp"
#endif

// ---------------------------------------------------------------------------
// block pool
// ---------------------------------------------------------------------------

extern void CmiPushNode(void* msg);

// Pushes a block onto one of a segment's lists (see ipc_shared_). Any number
// of PEs, in any process, may push at once.
inline static void pushList_(std::atomic<std::uintptr_t>& head,
                             CmiIpcBlock* block) {
  auto prev = head.load(std::memory_order_relaxed);
  do {
    block->next = prev;
  } while (!head.compare_exchange_weak(prev, block->orig,
                                       std::memory_order_release,
                                       std::memory_order_relaxed));
}

// Takes a whole list (newest first) and appends it to out, so that popping
// out from the back yields the oldest block first. The exchange hands the
// whole list to one caller, so several takers (the PEs sharing node_rq) each
// get a disjoint part; the head is written only when the list is not empty.
inline static void takeList_(std::atomic<std::uintptr_t>& head,
                             ipc_shared_* shared,
                             std::vector<CmiIpcBlock*>& out) {
  if (head.load(std::memory_order_relaxed) == cmi::ipc::max) return;
  auto off = head.exchange(cmi::ipc::max, std::memory_order_acquire);
  while (off != cmi::ipc::max) {
    auto* block = (CmiIpcBlock*)((char*)shared + off);
    out.push_back(block);
    off = block->next;
  }
}

void* CmiIpcBlockToMsg(CmiIpcBlock* block, bool init) {
  auto* msg = (char*)CmiIpcBlockToMsg(block);
  if (init) {
    // NOTE ( this is identical to code in CmiAlloc )
    CmiAssert(((uintptr_t)msg % ALIGN_BYTES) == 0);
    CMI_ZC_MSGTYPE((void*) msg) = CMK_REG_NO_ZC_MSG;
    CmiSetMsgNokeep((void *)msg, 0);
    // Pool memory is not registered with the backend, and nothing else ever
    // writes this field. A handler that forwards a message it received from
    // the pool to a PE on another host passes MRFIELD straight to issueAm,
    // and the LCI backend dereferences any non-null value, so say there is no region
    // here rather than relying on the segment's pages starting out zeroed.
    MRFIELD(msg) = comm_backend::MR_NULL;
    // block->size covers the chunk header too, so the space a message can
    // use is that much smaller -- CmiSize must not promise the difference.
    // A sender overwrites this with the message's real length below, which
    // is what CmiAlloc stores.
    CmiAssert(block->size > sizeof(CmiChunkHeader));
    SIZEFIELD(msg) = block->size - sizeof(CmiChunkHeader);
    REFFIELDSET(msg, 1);
  }
  return msg;
}

CmiIpcBlock* CmiMsgToIpcBlock(CmiIpcManager* manager, char* src, std::size_t len,
                           int node, int rank, int timeout) {
  char* dst;
  CmiIpcBlock* block;
  // check whether we miraculously got a usable block
  if ((block = CmiIsIpcBlock(manager, BLKSTART(src), node)) &&
      (node == block->segment_proc)) {
    dst = src;
  } else {
    std::pair<CmiIpcBlock*, CmiIpcAllocStatus> status;
    // we only want to attempt again if we fail due to a timeout:
    if (timeout > 0) {
      do {
        status = CmiAllocIpcBlock(manager, node, len + sizeof(CmiChunkHeader));
      } while ((--timeout) && (status.second == CMI_IPC_TIMEOUT));
    } else {
      do {
        status = CmiAllocIpcBlock(manager, node, len + sizeof(CmiChunkHeader));
        // never give up, never surrender!
      } while (status.second == CMI_IPC_TIMEOUT);
    }
    // grab the block from the rval
    block = status.first;
    if (block == nullptr) {
      return nullptr;
    } else {
      CmiAssert((block->sender_proc == manager->mine) &&
                (manager->mine == CmiMyNode()));
      dst = (char*)CmiIpcBlockToMsg(block, true);
      memcpy(dst, src, len);
      CmiFree(src);
    }
  }
  CMI_DEST_RANK(dst) = rank;
  // The block came out of a bin, so it is generally larger than the message
  // in it. Record what was actually written, the way CmiAlloc records the
  // requested size: a receiver that writes up to CmiSize would otherwise run
  // off the end of the message and into the next block's header. Freeing is
  // unaffected -- CmiFreeIpcBlock bins by block->size.
  SIZEFIELD(dst) = len;
  return block;
}

extern void CmiHandleImmediateMessage(void *msg);

void CmiDeliverIpcBlockMsg(CmiIpcBlock* block) {
  auto* msg = CmiIpcBlockToMsg(block);
  // the sender freed the block after sending it
  CMI_CHECK_NOT_FREED(msg, "IPC arrival: a freed message");
  auto& dest = CMI_DEST_RANK(msg);
  if (CpvInitialized(ipcRecvd_)) CpvAccess(ipcRecvd_)++;
  // The sender put a *rank* (or the node-datagram marker) in the header's
  // destination field, because that is all the pool needs to route within
  // this process. Put back what a message off the network would carry, so a
  // handler cannot tell the two apart: reconverse's own receive path and
  // Charm++ both read this field as a global PE number.
  if (dest == cmi::ipc::nodeDatagram) {
    dest = CmiMessageDestPENode;
    CmiPushNode(msg);
  } else {
    const int rank = (int)dest;
    dest = (CmiUInt4)(CmiNodeFirst(CmiMyNode()) + rank);
    CmiPushPE(rank, msg);
  }
}

inline static bool metadataReady_(CmiIpcManager* meta) {
  return meta && meta->shared[meta->mine].load(std::memory_order_acquire);
}

// Whether the pool is set up and this process shares its host with another,
// the only case in which anything can arrive through it. A process alone on
// its host may have more ranks than its segment has receive queues.
inline static bool hasPeers_(CmiIpcManager* meta) {
  return metadataReady_(meta) && meta->ready.load(std::memory_order_acquire) &&
         meta->nPeers > 1;
}

// Refills this PE's inbox with everything its receive queue and the process's
// node queue hold; returns whether it got any.
static bool refillInbox_(CmiIpcManager* meta, ipc_pe_state_& st) {
  auto* shared = meta->shared[meta->mine].load(std::memory_order_acquire);
  takeList_(shared->rq[CmiMyRank()].head, shared, st.inbox);
  takeList_(shared->node_rq.head, shared, st.inbox);
  return !st.inbox.empty();
}

CmiIpcBlock* CmiPopIpcBlock(CmiIpcManager* meta) {
  if (!hasPeers_(meta)) return nullptr;
  auto& st = meta->pe[CmiMyRank()];
  if (st.inbox.empty() && !refillInbox_(meta, st)) return nullptr;
  auto* block = st.inbox.back();
  st.inbox.pop_back();
  return block;
}

int CmiDeliverIpcInbox(CmiIpcManager* meta) {
  if (!hasPeers_(meta)) return 0;
  auto& st = meta->pe[CmiMyRank()];
  if (st.inbox.empty() && !refillInbox_(meta, st)) return 0;
  // Only what this pass took: delivering moves a message onto a local queue,
  // and the scheduler runs it on a later sweep.
  int n = 0;
  while (!st.inbox.empty()) {
    auto* block = st.inbox.back();
    st.inbox.pop_back();
    CmiDeliverIpcBlockMsg(block);
    n++;
  }
  return n;
}

bool CmiPushIpcBlock(CmiIpcManager* meta, CmiIpcBlock* block) {
  auto* shared = meta->shared[block->segment_proc].load(std::memory_order_acquire);
  CmiAssert(meta->mine == block->sender_proc);
  // CmiMsgToIpcBlock put the destination rank (or the node marker) here
  const auto rank = CMI_DEST_RANK(CmiIpcBlockToMsg(block));
  if (rank == cmi::ipc::nodeDatagram) {
    pushList_(shared->node_rq.head, block);
  } else {
    CmiAssert(rank < (CmiUInt4)kMaxIpcRanks);
    pushList_(shared->rq[rank].head, block);
  }
  return true;
}

std::pair<CmiIpcBlock*, CmiIpcAllocStatus> CmiAllocIpcBlock(CmiIpcManager* meta, int dstProc, std::size_t size) {
  auto dstNode = CmiPhysicalNodeID(CmiNodeFirst(dstProc));
  auto thisPe = CmiMyPe();
  auto thisProc = CmiMyNode();
  auto thisNode = CmiPhysicalNodeID(thisPe);
  if ((thisProc == dstProc) || (thisNode != dstNode)) {
    return std::make_pair((CmiIpcBlock*)nullptr, CMI_IPC_REMOTE_DESTINATION);
  }

  auto* shared = meta->shared[dstProc].load(std::memory_order_acquire);
  if (shared == nullptr || !meta->ready.load(std::memory_order_acquire)) {
    // the destination's segment hasn't been attached yet (startup window)
    return std::make_pair((CmiIpcBlock*)nullptr, CMI_IPC_TIMEOUT);
  }
  auto bin = whichBin_(size);
  if (bin >= (std::size_t)kIpcRetBins) {
    // larger than any block the free lists cover; the caller uses the network
    return std::make_pair((CmiIpcBlock*)nullptr, CMI_IPC_OUT_OF_MEMORY);
  }

  // This PE's private list of blocks of that size in that segment, refilled
  // with everything its receivers there have freed since it last looked
  auto& st = meta->pe[CmiMyRank()];
  auto& head = st.cache[meta->hostProc[dstProc]][bin];
  if (head == cmi::ipc::max) {
    // A peer maps the segment before its owner initializes it, and an
    // uninitialized segment is all zeros, which no list here reads as empty.
    // The owner publishes the heap last, so until it is set nothing in the
    // segment may be touched.
    if (shared->heap.load(std::memory_order_acquire) == cmi::ipc::nil) {
      return std::make_pair((CmiIpcBlock*)nullptr, CMI_IPC_TIMEOUT);
    }
    head = shared->ret[st.hostIdx].bin[bin].exchange(
        cmi::ipc::max, std::memory_order_acquire);
  }
  CmiIpcBlock* block;
  if (head != cmi::ipc::max) {
    block = (CmiIpcBlock*)((char*)shared + head);
    head = block->next;
  } else {
    // a new block from the segment's heap (initialized: checked above). The
    // heap moves only when the block fits, so a large request that does not
    // leaves the rest of the segment to smaller ones.
    auto totalSize = kCutOffPoints[bin];
    auto stride = sizeof(CmiIpcBlock) + totalSize;
    stride += (alignof(CmiIpcBlock) - stride % alignof(CmiIpcBlock)) %
              alignof(CmiIpcBlock);
    auto offset = shared->heap.load(std::memory_order_relaxed);
    do {
      if (offset + stride > shared->max) {
        // The segment's unused space is used up, and this PE has no freed
        // block of this size there: the message goes over the network.
        // Other senders' freed blocks are not available to this one.
        if (CpvInitialized(ipcPoolFull_)) CpvAccess(ipcPoolFull_)++;
        if (!ipcPoolFullNoticed_.exchange(true, std::memory_order_relaxed)) {
          CmiPrintf("Converse> +ipc: PE %d found process %d's shared-memory "
                    "segment full (%zu bytes); sends to it that find no "
                    "freed block of their size go over the network. "
                    "++ipcpoolsize sets the segment size.\n",
                    CmiMyPe(), dstProc,
                    (std::size_t)(shared->max - segmentBegin_()));
        }
        return std::make_pair((CmiIpcBlock*)nullptr, CMI_IPC_OUT_OF_MEMORY);
      }
    } while (!shared->heap.compare_exchange_weak(offset, offset + stride,
                                                 std::memory_order_relaxed));
    // the block's address is relative to the share
    block = (CmiIpcBlock*)((char*)shared + offset);
    CmiAssert(((std::uintptr_t)block % alignof(CmiIpcBlock)) == 0);
    new (block) CmiIpcBlock(totalSize, offset);
  }

  block->owner = st.hostIdx;
  block->segment_proc = dstProc;
  block->sender_proc = thisProc;

  return std::make_pair(block, CMI_IPC_SUCCESS);
}

void CmiFreeIpcBlock(CmiIpcManager* meta, CmiIpcBlock* block) {
  auto bin = whichBin_(block->size);
  CmiAssert(bin < (std::size_t)kIpcRetBins);
  CmiAssert(block->owner >= 0 && block->owner < kMaxIpcHostPes);
  auto* shared = meta->shared[block->segment_proc].load(std::memory_order_acquire);
  // back to the PE that allocated it, which takes its list whole
  pushList_(shared->ret[block->owner].bin[bin], block);
}

CmiIpcBlock* CmiIsIpcBlock(CmiIpcManager* meta, void* addr, int node) {
  auto* shared =
      meta ? meta->shared[node].load(std::memory_order_acquire) : nullptr;
  if (shared == nullptr) {
    return nullptr;
  }
  auto* begin = (char*)shared;
  auto* end = begin + shared->max;
  if (begin < addr && addr < end) {
    return (CmiIpcBlock*)((char*)addr - sizeof(CmiIpcBlock));
  } else {
    return nullptr;
  }
}

// ---------------------------------------------------------------------------
// setup
// ---------------------------------------------------------------------------

static const char* ipcModeName_(int mode) {
  switch (mode) {
    case CMI_IPC_MODE_POSIX_SHM: return "posixshm";
    case CMI_IPC_MODE_XPMEM: return "xpmem";
    default: return "none";
  }
}

// Whether xpmem is compiled in and this host's kernel actually offers it.
static bool ipcXpmemAvailable_(void) {
#if CMK_HAS_XPMEM
  return ipcXpmemUsable_();
#else
  return false;
#endif
}

// Picks the backend for this run. Every process on a host sees the same
// answer: auto has no run-time input, and an explicit xpmem stops the run on
// any host whose kernel does not expose it.
//
// auto is POSIX shared memory even where xpmem is available. Both carry a
// message with the same single memcpy, but they put the segment's pages on
// different NUMA domains: a POSIX shm page belongs to whichever process
// writes it first, which for a block is its sender, while an xpmem segment
// is its owner's private memory and every page lands on the owner's domain.
// With the two processes on different NUMA domains of a Frontier node, xpmem
// was 1.3x slower than POSIX shm at 2 KiB and 1.5-1.7x from 8 KiB up, and no
// faster anywhere else (README, "What it buys"; issue #263).
static int chooseIpcMode_(const char* requested) {
  if (requested == nullptr || strcmp(requested, "auto") == 0) {
    return CMI_IPC_MODE_POSIX_SHM;
  }
  if (strcmp(requested, "off") == 0 || strcmp(requested, "none") == 0) {
    return CMI_IPC_MODE_OFF;
  }
  if (strcmp(requested, "shm") == 0 || strcmp(requested, "posixshm") == 0 ||
      strcmp(requested, "pxshm") == 0) {
    return CMI_IPC_MODE_POSIX_SHM;
  }
  if (strcmp(requested, "xpmem") == 0) {
#if !CMK_HAS_XPMEM
    CmiAbort("+ipcmode xpmem: this reconverse was built without xpmem support "
             "(configure with -DRECONVERSE_ENABLE_XPMEM=ON and an xpmem "
             "installation on the search path)");
#endif
    if (!ipcXpmemAvailable_())
      CmiAbort("+ipcmode xpmem: /dev/xpmem is not available here -- the xpmem "
               "kernel module does not appear to be loaded on this host");
    return CMI_IPC_MODE_XPMEM;
  }
  CmiAbort("+ipcmode: unknown mode '%s' (expected auto, shm, xpmem or off)",
           requested);
  return CMI_IPC_MODE_OFF;
}

#ifndef _WIN32
// ---------------------------------------------------------------------------
// Host-level start of setup (doc/internals/shared-memory-ipc.md, "Start-up"):
// the host's first process starts the bootstrap of manager k in every process
// on the host once each of them has registered manager k.
// ---------------------------------------------------------------------------

struct ipc_gate_msg_ {
  char core[CmiMsgHeaderSizeBytes];
  std::size_t key;
  pid_t pid;  // "start": the pid of the host's first process (shm names)
};

CpvStaticDeclare(int, handle_registered_);
CpvStaticDeclare(int, handle_start_);
// On the host's first PE: for each key, how many other processes on this host
// have registered that manager.
using ipc_registered_map_ = std::map<std::size_t, int>;
CsvStaticDeclare(ipc_registered_map_, ipcRegistered_);

// Processes on this host, and this process's index among them (0 = first).
static int hostProcs_(int* index) {
  int* pes;
  int nPes;
  CmiGetPesOnPhysicalNode(CmiPhysicalNodeID(CmiMyPe()), &pes, &nPes);
  const int nSize = CmiMyNodeSize();
  if (index != nullptr) *index = CmiPhysicalRank(CmiMyPe()) / nSize;
  return nPes / nSize;
}

// Every setup message for key k follows "start k", which is sent only after
// every process on the host has registered k.
static CmiIpcManager* registeredManager_(std::size_t key) {
  auto& managers = CsvAccess(managers_);
  CmiAssert(key >= 1 && key <= managers.size());
  return managers[key - 1].get();
}

static void bootstrapManager_(CmiIpcManager* manager, pid_t leaderPid) {
  switch (CsvAccess(ipcMode_)) {
#if CMK_HAS_XPMEM
    case CMI_IPC_MODE_XPMEM:
      ipcBootstrapXpmem_(manager);
      break;
#endif
    default:
      ipcBootstrapShm_(manager, leaderPid);
      break;
  }
}

// Runs on the host's first PE: starts setup of manager k on every process of
// the host once this process and all the others have registered it.
static void startIfAllRegistered_(std::size_t key) {
  int nProcs = hostProcs_(nullptr);
  auto& registered = CsvAccess(ipcRegistered_);
  if (CsvAccess(managers_).size() < key) return;
  if (registered[key] < nProcs - 1) return;
  registered.erase(key);

  int* pes;
  int nPes;
  CmiGetPesOnPhysicalNode(CmiPhysicalNodeID(CmiMyPe()), &pes, &nPes);
  const int nSize = CmiMyNodeSize();
  for (int i = 1; i < nProcs; i++) {
    auto* msg = (ipc_gate_msg_*)CmiAlloc(sizeof(ipc_gate_msg_));
    CmiSetHandler(msg, CpvAccess(handle_start_));
    msg->key = key;
    msg->pid = getpid();
    CmiSyncSendAndFree(pes[i * nSize], sizeof(ipc_gate_msg_), (char*)msg);
  }
  bootstrapManager_(registeredManager_(key), getpid());
}

static void registeredHandler_(void* msg) {
  auto key = ((ipc_gate_msg_*)msg)->key;
  CmiFree(msg);
  CsvAccess(ipcRegistered_)[key]++;
  startIfAllRegistered_(key);
}

static void startHandler_(void* msg) {
  auto* start = (ipc_gate_msg_*)msg;
  auto key = start->key;
  auto pid = start->pid;
  CmiFree(msg);
  bootstrapManager_(registeredManager_(key), pid);
}

// Called by rank 0 after it registers manager k.
static void announceRegistered_(std::size_t key) {
  int index;
  hostProcs_(&index);
  if (index == 0) {
    startIfAllRegistered_(key);
    return;
  }
  auto* msg = (ipc_gate_msg_*)CmiAlloc(sizeof(ipc_gate_msg_));
  CmiSetHandler(msg, CpvAccess(handle_registered_));
  msg->key = key;
  CmiSyncSendAndFree(CmiGetFirstPeOnPhysicalNode(CmiPhysicalNodeID(CmiMyPe())),
                     sizeof(ipc_gate_msg_), (char*)msg);
}

#endif  // _WIN32

void CmiIpcInit(char** argv) {
  // Charm++ calls this too; whoever gets here first sets the run up.
  if (CpvInitialized(ipcInitDone_) && CpvAccess(ipcInitDone_)) return;
  CpvInitialize(int, ipcInitDone_);
  CpvAccess(ipcInitDone_) = 1;
  CpvInitialize(long, ipcSent_);
  CpvInitialize(long, ipcRecvd_);
  CpvInitialize(long, ipcPoolFull_);
  CpvInitialize(int, ipcNetworkOnly_);

  CsvInitialize(ipc_manager_map_, managers_);

  initSleepers_();
  initSegmentSize_(argv);

  // Register every backend's handlers whichever one is in use: handler ids
  // are assigned in call order and have to match across processes, and two
  // hosts in one job can disagree about whether xpmem is available.
#if CMK_HAS_XPMEM
  ipcInitXpmem_(argv);
#endif
#ifndef _WIN32
  CsvInitialize(ipc_registered_map_, ipcRegistered_);
  CpvInitialize(int, handle_registered_);
  CpvAccess(handle_registered_) = CmiRegisterHandler(registeredHandler_);
  CpvInitialize(int, handle_start_);
  CpvAccess(handle_start_) = CmiRegisterHandler(startHandler_);
#endif

  // The backend a pool would use if one is built. Charm++ drives its own
  // setup and never touches the flags below, so this is what it gets.
  if (CmiMyRank() == 0) CsvAccess(ipcMode_) = chooseIpcMode_(nullptr);
}

// The IPC options as given to the program. Each PE parses its own copy of
// argv, and removing an option from that copy leaves it in the caller's: a
// program that ConverseInit returns to with initret (NAMD) would then find
// +ipc still there and stop on an unknown option. So ConverseInit removes
// them from the caller's argv here, once per process and before the PE
// threads start, and the per-PE parsing below falls back to these values.
namespace {
struct IpcCliOptions_ {
  int on, off;
  char* mode;
  int poolSizeGiven, cutoffGiven;
  CmiInt8 poolSize, cutoff;
};
IpcCliOptions_ ipcCli_ = {0, 0, nullptr, 0, 0, 0, 0};
}  // namespace

void CmiIpcCliParse(char** argv) {
  // Every occurrence goes; the first one counts, as in the per-PE parsing.
  // No descriptions: that parsing lists the options for +help.
  while (CmiGetArgFlagDesc(argv, "+ipc", nullptr)) ipcCli_.on = 1;
  while (CmiGetArgFlagDesc(argv, "+noipc", nullptr)) ipcCli_.off = 1;
  char* mode = nullptr;
  while (CmiGetArgStringDesc(argv, "+ipcmode", &mode, nullptr))
    if (ipcCli_.mode == nullptr) ipcCli_.mode = strdup(mode);
  CmiInt8 value;
  while (CmiGetArgLongDesc(argv, "++" CMI_IPC_POOL_SIZE_ARG, &value, nullptr))
    if (!ipcCli_.poolSizeGiven) {
      ipcCli_.poolSizeGiven = 1;
      ipcCli_.poolSize = value;
    }
  while (CmiGetArgLongDesc(argv, "++" CMI_IPC_CUTOFF_ARG, &value, nullptr))
    if (!ipcCli_.cutoffGiven) {
      ipcCli_.cutoffGiven = 1;
      ipcCli_.cutoff = value;
    }
}

int CmiIpcCliLong_(char** argv, const char* arg, CmiInt8* value,
                   const char* desc) {
  if (CmiGetArgLongDesc(argv, arg, value, desc)) return 1;
  if (strcmp(arg, "++" CMI_IPC_POOL_SIZE_ARG) == 0 && ipcCli_.poolSizeGiven) {
    *value = ipcCli_.poolSize;
    return 1;
  }
  if (strcmp(arg, "++" CMI_IPC_CUTOFF_ARG) == 0 && ipcCli_.cutoffGiven) {
    *value = ipcCli_.cutoff;
    return 1;
  }
  return 0;
}

// Parses the flags that decide whether reconverse itself uses the pool, and
// consumes them whether or not it does. Runs on every PE. ConverseInit has
// normally removed them already (CmiIpcCliParse); what it read counts too.
void CmiIpcCliInit(char** argv) {
  char* modeArg = nullptr;
  const int on = CmiGetArgFlagDesc(
      argv, "+ipc", "use shared memory between processes on the same host") ||
      ipcCli_.on;
  const int off = CmiGetArgFlagDesc(argv, "+noipc",
                                    "do not use shared memory between "
                                    "processes on the same host (default)") ||
      ipcCli_.off;
  if (!CmiGetArgStringDesc(argv, "+ipcmode", &modeArg,
                           "shared-memory mechanism to use: auto, shm or xpmem"))
    modeArg = ipcCli_.mode;

  CmiIpcInit(argv);

  int mode = CMI_IPC_MODE_OFF;
  if (!off && (on || modeArg != nullptr)) {
    mode = chooseIpcMode_(modeArg);
  }
  if (CmiMyRank() == 0) {
    CsvAccess(ipcRequested_) = (mode != CMI_IPC_MODE_OFF);
    if (mode != CMI_IPC_MODE_OFF) CsvAccess(ipcMode_) = mode;
  }
  CmiNodeAllBarrier();
}

int CmiIpcRequested(void) { return CsvAccess(ipcRequested_); }

// Brings the pool up and blocks until every process on this host has mapped
// every other's segment. Called by every PE from converseRunPe, before the
// user's start function, so that a program can send over the pool from its
// very first message.
void CmiIpcStartup(void) {
  if (!CsvAccess(ipcRequested_)) return;

  if (CmiNumNodes() == 1) {
    if (CmiMyPe() == 0)
      CmiPrintf("Converse> +ipc ignored: this job has a single process, so "
                "there is no peer to share memory with.\n");
    if (CmiMyRank() == 0) CsvAccess(ipcRequested_) = 0;
    CmiNodeAllBarrier();
    return;
  }

  CmiIpcManager* manager = CmiMakeIpcManager(nullptr);
  if (CmiMyRank() == 0) CsvAccess(coreIpcManager_) = manager;
  CmiNodeAllBarrier();

  // Drive the scheduler until the exchange finishes. Only bootstrap messages
  // are in flight here: no process leaves this function before the barrier
  // below, and nothing has run the user's code yet.
  const double deadline = CmiWallTimer() + 120.0;
  while (!manager->ready.load(std::memory_order_acquire)) {
    CsdSchedulePoll();
    if (CmiWallTimer() > deadline)
      CmiAbort("+ipc: timed out setting up the %s pool on PE %d",
               ipcModeName_(CsvAccess(ipcMode_)), CmiMyPe());
  }
  CmiNodeAllBarrier();

  // Nobody may start sending until every peer has mapped our segment, and
  // nobody may leave startup until every peer's pool is usable.
  CmiBarrier();
}

CLINKAGE int CmiIpcEnabled(void) {
  auto* manager = CsvAccess(coreIpcManager_);
  return manager != nullptr && manager->ready.load(std::memory_order_acquire);
}

CLINKAGE const char* CmiIpcImplName(void) {
  return CmiIpcEnabled() ? ipcModeName_(CsvAccess(ipcMode_)) : "none";
}

CLINKAGE int CmiIpcNumPeers(void) {
  auto* manager = CsvAccess(coreIpcManager_);
  return manager ? manager->nPeers : 1;
}

CLINKAGE long CmiIpcMessagesSent(void) {
  return CpvInitialized(ipcSent_) ? CpvAccess(ipcSent_) : 0;
}

CLINKAGE long CmiIpcMessagesReceived(void) {
  return CpvInitialized(ipcRecvd_) ? CpvAccess(ipcRecvd_) : 0;
}

CLINKAGE long CmiIpcPoolFullSends(void) {
  return CpvInitialized(ipcPoolFull_) ? CpvAccess(ipcPoolFull_) : 0;
}

CLINKAGE size_t CmiIpcPoolBytesUsed(void) {
  auto* manager = CsvAccess(coreIpcManager_);
  if (!metadataReady_(manager)) return 0;
  auto* shared = manager->shared[manager->mine].load(std::memory_order_acquire);
  auto heap = shared->heap.load(std::memory_order_relaxed);
  return heap == cmi::ipc::nil ? 0 : (size_t)(heap - segmentBegin_());
}

CLINKAGE void CmiIpcBeginNetworkOnly(void) {
  // Uninitialized means CmiIpcInit has not run, so there is no pool to keep
  // sends off of and nothing to do.
  if (CpvInitialized(ipcNetworkOnly_)) CpvAccess(ipcNetworkOnly_)++;
}

CLINKAGE void CmiIpcEndNetworkOnly(void) {
  if (!CpvInitialized(ipcNetworkOnly_)) return;
  CmiEnforceMsg(CpvAccess(ipcNetworkOnly_) > 0,
                "CmiIpcEndNetworkOnly without a matching "
                "CmiIpcBeginNetworkOnly");
  CpvAccess(ipcNetworkOnly_)--;
}

bool CmiIpcUsesXpmem(void) {
#if CMK_HAS_XPMEM
  return CmiIpcEnabled() && CsvAccess(ipcMode_) == CMI_IPC_MODE_XPMEM;
#else
  return false;
#endif
}

void* CmiIpcXpmemAttach(int node, std::uintptr_t addr, std::size_t bytes,
                        void** attachment) {
  *attachment = nullptr;
#if CMK_HAS_XPMEM
  if (!CmiIpcUsesXpmem() || bytes == 0 || !CmiIpcReaches(node)) return nullptr;
  auto* meta = static_cast<ipcManagerXpmem_*>(CsvAccess(coreIpcManager_));
  // The segment the pool exported exports the whole address space
  // (xpmem_make(0, XPMEM_MAXADDR_SIZE)), so its access id reaches any
  // address of the peer.
  auto apid = meta->get_instance(node);
  if (apid < 0) return nullptr;
  const std::uintptr_t page = (std::uintptr_t)getpagesize();
  const std::uintptr_t base = addr & ~(page - 1);
  const std::uintptr_t bound = (addr + bytes + page - 1) & ~(page - 1);
  using offset_type = decltype(xpmem_addr::offset);
  xpmem_addr xa{.apid = apid, .offset = (offset_type)base};
  void* ctx = xpmem_attach(xa, bound - base, NULL);
  if (ctx == (void*)-1) return nullptr;
  *attachment = ctx;
  return (char*)ctx + (addr - base);
#else
  (void)node;
  (void)addr;
  (void)bytes;
  return nullptr;
#endif
}

void CmiIpcXpmemDetach(void* attachment) {
#if CMK_HAS_XPMEM
  if (attachment != nullptr) xpmem_detach(attachment);
#else
  (void)attachment;
#endif
}

bool CmiIpcReaches(int destNode) {
  auto* manager = CsvAccess(coreIpcManager_);
  if (manager == nullptr) return false;
  // Acquire-load of the flag the setup code released: it orders this PE's
  // reads of peers[] (written once, by PE 0, during setup) after those
  // writes, and it keeps sends off a pool whose segments are not all mapped.
  if (!manager->ready.load(std::memory_order_acquire)) return false;
  // one load rules out every destination the pool cannot reach
  return destNode >= 0 && destNode < (int)manager->peers.size() &&
         manager->peers[destNode];
}

bool CmiIpcTrySendAndFree(int destNode, int destRank, int messageSize,
                          void* msg) {
  if (!CmiIpcReaches(destNode)) return false;
  // The caller is inside a CmiIpcBeginNetworkOnly() scope: it has a network
  // operation in flight that this message must not overtake, so the pool is
  // not an option here however well it would fit.
  if (CpvAccess(ipcNetworkOnly_) > 0) return false;
  auto* manager = CsvAccess(coreIpcManager_);
  if ((std::size_t)messageSize > CmiRecommendedIpcBlockCutoff()) return false;

  auto* block = CmiMsgToIpcBlock(manager, (char*)msg, (std::size_t)messageSize,
                                 destNode, destRank, cmi::ipc::defaultTimeout);
  if (block == nullptr) return false;
  // the receiver's queue is only ever blocked by another pusher, briefly
  while (!CmiPushIpcBlock(manager, block))
    ;
  CpvAccess(ipcSent_)++;
  return true;
}

CmiIpcManager* CmiMakeIpcManager(CthThread th) {
#if CMK_SHRINK_EXPAND
  CmiRescaleRefusePool();
#endif
#ifdef _WIN32
  // Only a Charm++ build with --enable-shmem gets here. Reconverse's own +ipc
  // stops in CmiIpcStartup, since a Windows job is always a single process.
  (void)th;
  CmiAbort("the shared-memory IPC pool is not available on Windows, where "
           "reconverse runs a single process; build Charm++ without "
           "--enable-shmem");
  return nullptr;
#else
  // every PE, before the segments exist: any process may create and size a
  // peer's segment, so all of them must agree on its size
  sizeSegmentForHost_();
  putSleeper_(th);

  // ensure all sleepers are reg'd
  CmiNodeAllBarrier();

  // reconverse's own startup may already have brought a pool up; hand that
  // one back rather than building a second pool nobody would drain
  if (auto* existing = CsvAccess(coreIpcManager_)) {
    if (CmiMyRank() == 0) awakenSleepers_();
    CmiNodeAllBarrier();
    return existing;
  }

  CmiIpcManager* manager = nullptr;
  if (CmiMyRank() == 0) {
    auto key = CsvAccess(managers_).size() + 1;
    switch (CsvAccess(ipcMode_)) {
#if CMK_HAS_XPMEM
      case CMI_IPC_MODE_XPMEM:
        manager = ipcMakeManagerXpmem_(key);
        break;
#endif
      default:
        manager = ipcMakeManagerShm_(key);
        break;
    }
    // a peer's setup message is looked up by key; the bootstrap starts when
    // every process on this host has registered this key
    CsvAccess(managers_).emplace_back(manager);
    announceRegistered_(key);
    // signal the metadata is ready
    CmiNodeAllBarrier();
    return manager;
  } else {
    // pause until the metadata is ready
    CmiNodeAllBarrier();
    return CsvAccess(managers_).back().get();
  }
#endif
}
