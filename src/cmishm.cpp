// POSIX shared memory backend for the IPC pool.
//
// Included by cmishmem.cpp (not compiled on its own) so that the pool's
// block allocator, the sleeper list and the manager registry are shared with
// the other backends in one translation unit.
//
// Each process creates one shm segment named after the pid of its host's
// leader process and its own logical node number, and maps the segment of
// every other process on the host. The leader's pid is the only thing that
// cannot be derived locally; the leader's "start" message carries it
// (cmishmem.cpp, host-level start of setup).
#include <cerrno>
#include <dlfcn.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/shm.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <memory>

CsvStaticDeclare(pid_t, node_pid);

struct ipcManagerShm_;
static void openAllShared_(ipcManagerShm_*);

#define CMI_SHARED_FMT "cmi_pid%lu_node%d_shared_"

// opens and maps the shared memory segment of a given process
static ipc_shared_* openShared_(int node) {
  // determine the size of the shared segment
  // (adding the size of the queues and what nots)
  auto size = CpvAccess(kSegmentSize) + sizeof(ipc_shared_);
  // generate a name for this pe
  auto slen = snprintf(NULL, 0, CMI_SHARED_FMT, (std::size_t)CsvAccess(node_pid), node);
  auto name = new char[slen + 1];
  snprintf(name, slen + 1, CMI_SHARED_FMT, (std::size_t)CsvAccess(node_pid), node);
  DEBUGF(("%d> opening share %s\n", CmiMyPe(), name));
  // try opening the share exclusively
  auto fd = shm_open(name, O_CREAT | O_EXCL | O_RDWR, 0666);
  // if we succeed, we're the first accessor, so:
  if (fd >= 0) {
    // truncate it to the correct size
    auto status = ftruncate(fd, size);
    CmiEnforceMsg(status >= 0, "could not size shm segment %s to %zu bytes: "
                  "%s (is /dev/shm large enough for %d processes?)",
                  name, size, strerror(errno), (int)CmiNumNodes());
  } else {
    const int createErrno = errno;
    // otherwise just open it -- but the segment becomes visible to
    // shm_open the instant its creator's O_CREAT succeeds, before that
    // creator has called ftruncate. Every rank races to open every
    // segment name (including its own), so we may win this open before
    // the true creator has resized the file; mmap-ing and touching it
    // while it's still 0 bytes is a SIGBUS. Poll fstat until the size
    // lands.
    fd = shm_open(name, O_RDWR, 0666);
    CmiEnforceMsg(fd >= 0, "could not open shm segment %s: %s (creating it "
                  "failed with: %s)", name, strerror(errno),
                  strerror(createErrno));
    struct stat st;
    const int kMaxAttempts = 10000;  // ~1s at 100us/attempt
    for (auto attempt = 0;; attempt++) {
      // NOTE: this has to stay outside CmiAssert -- an optimized build drops
      // the whole expression, so the call never happens and the loop spins on
      // an uninitialized st until it times out.
      CmiEnforceMsg(fstat(fd, &st) == 0, "could not stat shm segment %s: %s",
                    name, strerror(errno));
      if ((std::size_t)st.st_size >= size) break;
      CmiEnforceMsg(attempt < kMaxAttempts,
                    "timed out waiting for shm segment %s to be sized: it is "
                    "%zu bytes, %zu were expected",
                    name, (std::size_t)st.st_size, size);
      usleep(100);
    }
  }
  // map the segment to an address:
  auto* res = (ipc_shared_*)mmap(nullptr, size, PROT_READ | PROT_WRITE,
                                 MAP_SHARED, fd, 0);
  CmiEnforceMsg(res != MAP_FAILED, "could not map shm segment %s (%zu bytes): "
                "%s", name, size, strerror(errno));
  // the mapping keeps the segment; the descriptor is not needed again
  close(fd);
  // then delete the name
  delete[] name;
  return res;
}

// This process's segment name, removed at exit by unlinkOwnSegment_.
static char ownSegment_[64];

// At exit: removes this process's segment name, and nothing else, as in the
// region arena's atExit (conv-region-shm.cpp). An exit() called on one PE
// runs this while other PEs still poll the pool, so nothing is unmapped or
// freed; the kernel does that at process end.
static void unlinkOwnSegment_() { shm_unlink(ownSegment_); }

struct ipcManagerShm_ : public CmiIpcManager {
  ipcManagerShm_(std::size_t key) : CmiIpcManager(key) {
    CsvInitialize(pid_t, node_pid);
  }
};

static void openAllShared_(ipcManagerShm_* meta) {
  int* pes;
  int nPes;
  int thisNode = CmiPhysicalNodeID(CmiMyPe());
  CmiGetPesOnPhysicalNode(thisNode, &pes, &nPes);
  int nSize = CmiMyNodeSize();
  int nProcs = nPes / nSize;
  // the node pid is known by now (set by ipcBootstrapShm_)
  snprintf(ownSegment_, sizeof(ownSegment_), CMI_SHARED_FMT,
           (std::size_t)CsvAccess(node_pid), meta->mine);
  static const int registered = atexit(unlinkOwnSegment_);
  (void)registered;
  // for each rank in this physical node:
  for (auto rank = 0; rank < nProcs; rank++) {
    // open its shared segment
    auto pe = pes[rank * nSize];
    auto proc = CmiNodeOf(pe);
    auto* seg = openShared_(proc);
    // initializing it if it's ours
    if (proc == meta->mine) initIpcShared_(seg);
    // release-store: publishes the mapped (and, for ours, initialized)
    // segment to PE threads polling metadataReady_/CmiAllocIpcBlock
    meta->shared[proc].store(seg, std::memory_order_release);
  }
  DEBUGF(("%d> finished opening all shared\n", meta->mine));
  finishSetup_(meta);
}

// Runs on rank 0 only, with every other rank of this process waiting on the
// node barrier in CmiMakeIpcManager.
static CmiIpcManager* ipcMakeManagerShm_(std::size_t key) {
  return new ipcManagerShm_(key);
}

// Runs on rank 0 when this host starts setting up the pool, with the pid of
// the host's first process; maps every segment on the host.
static void ipcBootstrapShm_(CmiIpcManager* base, pid_t leaderPid) {
  auto* meta = static_cast<ipcManagerShm_*>(base);
  CsvAccess(node_pid) = leaderPid;
  if (CmiMyPe() == 0) {
    int* pes;
    int nPes;
    CmiGetPesOnPhysicalNode(CmiPhysicalNodeID(CmiMyPe()), &pes, &nPes);
    if (nPes > CmiMyNodeSize()) printIpcStartupMessage_("pxshm");
  }
  openAllShared_(meta);
  awakenSleepers_();
}
