// XPMEM backend for the IPC pool.
//
// Included by cmishmem.cpp (not compiled on its own), and only when the build
// found xpmem. Where the POSIX shm backend puts the pool in a file both
// processes map, this one keeps the pool in ordinary heap memory and lets
// peers attach to it directly: each process exports its address space with
// xpmem_make and broadcasts the resulting segment id, and each peer turns
// that id plus the pool's address into a local mapping with xpmem_get and
// xpmem_attach.
//
// Whether that works at run time depends on the xpmem kernel module being
// loaded, which the library cannot tell us before /dev/xpmem is opened. See
// ipcXpmemUsable_() -- +ipcmode xpmem stops the run when it says no. auto
// never picks this backend (see chooseIpcMode_ in cmishmem.cpp).
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <map>
#include <memory>
#include <mutex>
#include <vector>

extern "C" {
#include <xpmem.h>
}

// "borrowed" from VADER
// (https://github.com/open-mpi/ompi/tree/386ba164557bb8115131921041757be94a989646/opal/mca/smsc/xpmem)
#define OPAL_DOWN_ALIGN(x, a, t) ((x) & ~(((t)(a)-1)))
#define OPAL_DOWN_ALIGN_PTR(x, a, t) \
  ((t)OPAL_DOWN_ALIGN((uintptr_t)x, a, uintptr_t))
#define OPAL_ALIGN(x, a, t) (((x) + ((t)(a)-1)) & ~(((t)(a)-1)))
#define OPAL_ALIGN_PTR(x, a, t) ((t)OPAL_ALIGN((uintptr_t)x, a, uintptr_t))
#define OPAL_ALIGN_PAD_AMOUNT(x, s) \
  ((~((uintptr_t)(x)) + 1) & ((uintptr_t)(s)-1))

CpvStaticDeclare(int, handle_init);

struct init_msg_ {
  char core[CmiMsgHeaderSizeBytes];
  std::size_t key;
  int from;
  xpmem_segid_t segid;
  ipc_shared_* shared;
  // Size of the exporter's pool. The importer has to attach the whole pool,
  // not just its header: a block handed back by the allocator can sit
  // anywhere in it, and an attachment that only covers sizeof(ipc_shared_)
  // faults the moment a peer writes past the header.
  std::size_t span;
};

// Reports whether xpmem can actually be used in this run. The library links
// fine on any Cray system, but xpmem_make fails with ENOENT unless the kernel
// module is loaded and /dev/xpmem exists, which is a per-host property that
// only shows up at run time.
static bool ipcXpmemUsable_(void) {
  int fd = open("/dev/xpmem", O_RDWR);
  if (fd < 0) return false;
  close(fd);
  return true;
}

// This process's segment: private memory of its own, which peers reach
// through xpmem. It comes from mmap rather than operator new for two reasons.
// ipc_shared_ keeps each list head on its own cache line (alignas(64)), and
// operator new promises only 16-byte alignment -- glibc hands back a block
// this large 16 bytes past a page boundary, or, under the glibc malloc tuning,
// from the heap at any multiple of 16. And a fresh anonymous mapping is
// zero-filled, as a POSIX shm segment is, so no field the pool forgets to
// initialize can differ between the two backends.
//
// Every page is the owner's memory, so it lands on the owner's NUMA domain
// whichever peer writes it first (see chooseIpcMode_ for what that costs).
static ipc_shared_* makeXpmemSegment_(void) {
  const auto size = sizeof(ipc_shared_) + CpvAccess(kSegmentSize);
  void* mem = mmap(nullptr, size, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  CmiEnforceMsg(mem != MAP_FAILED,
                "could not map a %zu-byte xpmem pool segment: %s", size,
                strerror(errno));
  auto* shared = (ipc_shared_*)mem;
  initIpcShared_(shared);
  return shared;
}

// NOTE ( we should eventually detach xpmem segments at close )
//      ( it's not urgently needed since xpmem does it for us )
struct ipcManagerXpmem_ : public CmiIpcManager {
  // maps ranks to segments
  std::map<int, xpmem_segid_t> segments;
  // maps segments to xpmem apids
  std::map<xpmem_segid_t, xpmem_apid_t> instances;
  // Guards the two maps. At start-up only the first PE of the process uses
  // them; afterwards any PE may, through CmiIpcXpmemAttach (regions'
  // attachments of user memory). Recursive, since get_instance calls
  // get_segment, which may call put_segment.
  std::recursive_mutex lock;
  // size of this process's own pool, sent to peers so they attach all of it
  std::size_t span;
  // whether this process has sent its segment id to its peers
  bool bootstrapped = false;
  // create our local shared data
  ipcManagerXpmem_(std::size_t key) : CmiIpcManager(key) {
    this->span = sizeof(ipc_shared_) + CpvAccess(kSegmentSize);
    this->shared[this->mine].store(makeXpmemSegment_(),
                                   std::memory_order_release);
  }

  void put_segment(int proc, const xpmem_segid_t& segid) {
    std::lock_guard<std::recursive_mutex> guard(this->lock);
    auto ins = this->segments.emplace(proc, segid);
    CmiAssert(ins.second);
  }

  xpmem_segid_t get_segment(int proc) {
    std::lock_guard<std::recursive_mutex> guard(this->lock);
    auto search = this->segments.find(proc);
    if (search == std::end(this->segments)) {
      if (mine == proc) {
        auto segid =
            xpmem_make(0, XPMEM_MAXADDR_SIZE, XPMEM_PERMIT_MODE, (void*)0666);
        CmiEnforceMsg(segid >= 0,
                      "xpmem_make failed -- is the xpmem kernel module "
                      "loaded on this host?");
        this->put_segment(mine, segid);
        return segid;
      } else {
        return -1;
      }
    } else {
      return search->second;
    }
  }

  xpmem_apid_t get_instance(int proc) {
    std::lock_guard<std::recursive_mutex> guard(this->lock);
    auto segid = this->get_segment(proc);
    if (segid >= 0) {
      auto search = this->instances.find(segid);
      if (search == std::end(this->instances)) {
        auto apid = xpmem_get(segid, XPMEM_RDWR, XPMEM_PERMIT_MODE, NULL);
        // not CmiAssert: an optimized build drops it, and a negative apid
        // then surfaces much later as an xpmem_attach that returns -1
        CmiEnforceMsg(apid >= 0,
                      "xpmem_get failed for process %d's segment: %s", proc,
                      strerror(errno));
        auto ins = this->instances.emplace(segid, apid);
        CmiAssert(ins.second);
        search = ins.first;
      }
      return search->second;
    } else {
      return -1;
    }
  }
};

static void* translateAddr_(ipcManagerXpmem_* meta, int proc, void* remote_ptr,
                            const std::size_t& size) {
  if (proc == meta->mine) {
    return remote_ptr;
  } else {
    auto apid = meta->get_instance(proc);
    CmiEnforceMsg(apid >= 0, "no xpmem access id for process %d", proc);
    // this magic was borrowed from VADER
    uintptr_t attach_align = 1 << 23;
    auto base = OPAL_DOWN_ALIGN_PTR(remote_ptr, attach_align, uintptr_t);
    auto bound =
        OPAL_ALIGN_PTR((char*)remote_ptr + size - 1, attach_align, uintptr_t) +
        1;

    using offset_type = decltype(xpmem_addr::offset);
    xpmem_addr addr{.apid = apid, .offset = (offset_type)base};
    auto* ctx = xpmem_attach(addr, bound - base, NULL);
    CmiEnforceMsg(ctx != (void*)-1,
                  "xpmem_attach of %zu bytes of process %d's pool failed: %s",
                  (std::size_t)(bound - base), proc, strerror(errno));

    return (void*)((uintptr_t)ctx +
                   (ptrdiff_t)((uintptr_t)remote_ptr - (uintptr_t)base));
  }
}

// The pool is ready once this process has sent its own segment id and has
// attached every peer's.
static void finishIfComplete_(ipcManagerXpmem_* meta) {
  if (!meta->bootstrapped) return;
  // count the segments attached so far (the vector is pre-sized, so
  // occupancy -- not size -- tracks received peer messages)
  int nAttached = 0;
  for (auto& seg : meta->shared) {
    if (seg.load(std::memory_order_relaxed) != nullptr) nAttached++;
  }
  if (meta->nPeers != nAttached) return;
  if (CmiMyPe() == 0) printIpcStartupMessage_("xpmem");
  finishSetup_(meta);
  awakenSleepers_();
}

static void handleInitialize_(void* msg) {
  auto* imsg = (init_msg_*)msg;
  auto* meta = static_cast<ipcManagerXpmem_*>(registeredManager_(imsg->key));
  // extract the segment id and shared region
  // from the msg (registering it in our metadata)
  meta->put_segment(imsg->from, imsg->segid);
  auto* peer = (ipc_shared_*)translateAddr_(meta, imsg->from, imsg->shared,
                                            imsg->span);
  meta->shared[imsg->from].store(peer, std::memory_order_release);
  CmiFree(imsg);
  finishIfComplete_(meta);
}

static void ipcInitXpmem_(char** argv) {
  CpvInitialize(int, handle_init);
  CpvAccess(handle_init) = CmiRegisterHandler(handleInitialize_);
}

// Runs on rank 0 only, with every other rank of this process waiting on the
// node barrier in CmiMakeIpcManager.
static CmiIpcManager* ipcMakeManagerXpmem_(std::size_t key) {
  auto* meta = new ipcManagerXpmem_(key);
  int* pes;
  int nPes;
  CmiGetPesOnPhysicalNode(CmiPhysicalNodeID(CmiMyPe()), &pes, &nPes);
  meta->nPeers = nPes / CmiMyNodeSize();
  return meta;
}

// Runs on rank 0 when this host starts setting up the pool: publishes this
// process's segment id to its peers on this host.
static void ipcBootstrapXpmem_(CmiIpcManager* base) {
  auto* meta = static_cast<ipcManagerXpmem_*>(base);
  int* pes;
  int nPes;
  auto thisPe = CmiMyPe();
  CmiGetPesOnPhysicalNode(CmiPhysicalNodeID(thisPe), &pes, &nPes);
  auto nSize = CmiMyNodeSize();
  auto nProcs = meta->nPeers;

  if (nProcs <= 1) {
    // sole process on this host: nothing to attach
    meta->bootstrapped = true;
    finishIfComplete_(meta);
    return;
  }

  auto* imsg = (init_msg_*)CmiAlloc(sizeof(init_msg_));
  CmiSetHandler(imsg, CpvAccess(handle_init));
  imsg->key = meta->key;
  imsg->from = meta->mine;
  imsg->segid = meta->get_segment(meta->mine);
  imsg->shared = meta->shared[meta->mine].load(std::memory_order_relaxed);
  imsg->span = meta->span;
  // send messages to all the pes on this node
  for (auto i = 0; i < nProcs; i++) {
    auto& pe = pes[i * nSize];
    auto last = i == (nProcs - 1);
    if (pe == thisPe) {
      if (last) {
        CmiFree(imsg);
      }
      continue;
    } else if (last) {
      // free'ing with the last send
      CmiSyncSendAndFree(pe, sizeof(init_msg_), (char*)imsg);
    } else {
      // then sending (without free) otherwise
      CmiSyncSend(pe, sizeof(init_msg_), (char*)imsg);
    }
  }
  meta->bootstrapped = true;
  finishIfComplete_(meta);
}
