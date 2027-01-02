#ifndef RECONVERSE_COMM_BACKEND_LCI_H
#define RECONVERSE_COMM_BACKEND_LCI_H

#include "lci.hpp"
#include <atomic>
#include "comm_backend_internal.h"

#include <deque>
#include <memory>
#include <mutex>
#include <unordered_set>

namespace comm_backend {
namespace lci_impl {
struct localCallbackArgs;

// Registrations and deregistrations in progress on one device, and the polls
// that gave way to them (see CommBackendLCI::pollGivesWayToMR). On its own
// cache line.
struct alignas(CMI_CACHE_LINE_SIZE) DeviceMRCalls {
  std::atomic<int> count{0};
  // When a poll first gave way since count was last zero, in steady_clock
  // nanoseconds; 0 if none has.
  std::atomic<int64_t> givingWaySince{0};
  std::atomic<uint64_t> skipped{0};     // polls skipped, for +lci_send_stats
  std::atomic<uint64_t> overLimit{0};   // polls made past kMRWaitLimitNs
};

// A breach of the comm_backend interface with direct access to CmiAlloc/CmiFree
// There are another way to do this, but this is the simplest way to do it
struct AllocatorLCI : lci::allocator_base_t {
  // LCI asks for 0 bytes for a message without payload, which is what carries
  // the signal where LCI emulates a put with signal: the write, then a
  // zero-length message (cxi without FI_CXI_ENABLE_WRITEDATA or with a
  // libfabric older than 2.7, and +lci_put_signal_emulate). CmiAlloc refuses
  // 0 bytes: it prints "CmiAlloc: size <= 0" and returns NULL, once per
  // signal. Such a request gets a shared empty buffer instead, which nothing
  // writes (LCI copies 0 bytes into it) and deallocate ignores.
  static void *emptyBuffer() {
    static char empty[1];
    return empty;
  }
  void *allocate(size_t size) override {
    return size == 0 ? emptyBuffer() : CmiAlloc(size);
  }

#if RECONVERSE_LCI_ALLOCATE_WITH_MR
  // A rendezvous AM's receive buffer, with the registration its pool block
  // already has on `device`. Left out for an LCI without the hook (see
  // CMakeLists.txt in this directory); LCI then registers each buffer itself.
  void *allocate_with_mr(size_t size, lci::device_t device,
                         lci::mr_t *mr) override;
#endif

  void deallocate(void *ptr) override {
    if (ptr != nullptr && ptr != emptyBuffer()) CmiFree(ptr);
  }
};

struct MempoolOptions {
  size_t mempool_init_size;
  size_t mempool_expand_size;
  long long mempool_max_size;
  size_t mempool_lb_size;
  size_t mempool_rb_size;
};

static MempoolOptions mempool_options = {
  MEMPOOL_INIT_SIZE_MB_DEFAULT * ONE_MB,
  MEMPOOL_EXPAND_SIZE_MB_DEFAULT * ONE_MB,
  MEMPOOL_MAX_SIZE_MB_DEFAULT * ONE_MB,
  MEMPOOL_LB_DEFAULT,
  MEMPOOL_RB_DEFAULT
};

class CommBackendLCI : public CommBackendBase {
public:
  void init(char **argv) override;
  void init_mempool() override;
  void exit() override;
  void abortAll(int exit_code, const char *msg) override;
  void initThread(int thread_id, int num_threads) override;
  void exitThread() override;
  int getMyNodeId() override;
  int getNumNodes() override;
  bool isRMACapable() override { return true; }
  AmHandler registerAmHandler(CompHandler handler) override;
  void issueAm(int rank, const void *local_buf, size_t size, mr_t mr,
               CompHandler localComp, AmHandler remoteComp, void *user_context) override;
  void issueRget(int rank, const void *local_buf, size_t size, mr_t local_mr,
                 void* remote_buf, void *rmr,
                 CompHandler localComp, void *user_context) override;
  void issueRput(int rank, const void *local_buf, size_t size, mr_t local_mr,
                 uintptr_t remote_disp, void *rmr,
                 CompHandler localComp, void *user_context) override;
  bool isPutSignalCapable() override { return m_put_signal_capable; }
  size_t getMaxEagerBytes() override { return m_maxEager; }
  bool isPutSignalNative() override {
    return m_put_signal_capable && m_put_signal_native && !m_put_signal_emulate;
  }
  int registerPutSignalKind(PutSignalHandler handler, void *ctx,
                            int nranks) override;
  void issueRputSignal(int rank, const void *local_buf, size_t size,
                       mr_t local_mr, uintptr_t remote_disp, void *rmr,
                       int dest_rank, int kind, uint16_t signal,
                       CompHandler localComp, void *user_context) override;
  // +lci_put_signal_emulate: the zero-length message that carries a signal
  // once its put has completed
  void sendEmulatedSignal(int rank, int dev, lci::rcomp_t rcomp,
                          uint16_t signal);
  bool progress(void) override;
  bool threadMustPoll() override;
  void flushSends(bool mayGiveUp) override;
  void barrier(void) override;
  bool canAllreduce(void) override { return true; }
  void allreduceSumLong(long *inout, int n) override;
#if RECONVERSE_LCI_RECONFIGURE
  bool canReconfigure(void) override;
  void reconfigure(const std::vector<int> &survivors, int newNodeId,
                   const std::vector<std::vector<char>> &newcomers,
                   QuietFn quiet) override;
  std::vector<char> networkAddress(void) override;
  std::string networkProvider(void) override;
  void join(const std::vector<char> &table, int numNodes, int nodeId) override;
#endif
  mr_t registerMemory(void *addr, size_t size) override;
  // registerMemory, then registered on every device at once; aborts if the
  // network refuses it
  mr_t registerMemoryAllDevices(void *addr, size_t size);
  bool ensureRegisteredFor(mr_t mr, const void *rkey, char *why,
                           size_t whyBytes) override;
  bool tryGetRMR(mr_t mr, const void *base, void *addr, size_t size, char *why,
                 size_t whyBytes) override;
  // The registration of a region on one of our devices, for LCI to receive into
  lci::mr_t getMRForDevice(mr_t mr, lci::device_t device);
  size_t getRMR(mr_t mr, const void *base, void *addr, size_t size) override;
  void deregisterMemory(mr_t mr) override;

  void *malloc(int n_bytes) override;
  void free(void* msg) override;
private:
  struct threadContext {
    int thread_id;
    lci::device_t device;
  };

  std::vector<lci::device_t> m_devices;
  // One trylock per device: prevents concurrent fi_cq_read calls on the same CQ
  // (OFI fi_cq_read is not thread-safe without FI_THREAD_SAFE domain).
  // Each lock on its own cache line, so polling one device does not
  // invalidate the line holding the other devices' locks.
  struct alignas(CMI_CACHE_LINE_SIZE) PaddedLock {
    std::atomic<bool> v{false};
  };
  std::vector<PaddedLock> m_progress_locks;
  std::vector<DeviceMRCalls> m_mr_calls;
  // +lci_poll_yields_to_mr; on by default on macOS with the OFI backend
  bool m_poll_yields_to_mr = false;
  // Where to count an LCI call that registers or deregisters on dev, or null
  // if nothing is counted (registers false, or the option is off)
  DeviceMRCalls *mrCallsFor(int dev, bool registers = true);
  bool pollGivesWayToMR(int dev);
  lci::comp_t m_local_comp;
  lci::comp_t m_remote_comp;
  lci::rcomp_t m_rcomp;
  // Put with signal. Each kind has one rcomp per local rank, so the 16-bit
  // signal names one of 65536 entries of that rank, and the rcomp says which
  // rank and kind. Behind each rcomp is a PutSignalComp, which knows both;
  // the signal is the put's tag, carried with the rcomp in the immediate
  // data of a write with immediate data (ibv, ofi fi_writedata), or of the
  // zero-length message that follows the write where LCI emulates it
  // (support_putimm false). Kinds are published once, before any put of
  // theirs, so issueRputSignal reads them without a lock.
  static constexpr int kMaxPutSignalKinds = 64;
  struct PutSignalKind {
    std::vector<lci::comp_t> comps;    // per local rank
    std::vector<lci::rcomp_t> rcomps;  // per local rank
  };
  std::atomic<PutSignalKind *> m_put_signal_kinds[kMaxPutSignalKinds] = {};
  std::atomic<int> m_num_put_signal_kinds{0};
  bool m_put_signal_capable = false;
  // The provider has write with immediate data (LCI's support_putimm);
  // otherwise LCI emulates it
  bool m_put_signal_native = false;
  // +lci_put_signal_emulate: reconverse posts the write, and after its
  // completion the zero-length message, as LCI does without support_putimm,
  // so that path can be tested where the provider has write with immediate
  // data
  bool m_put_signal_emulate = false;
  lci::comp_t m_emulated_signal_comp;
  AllocatorLCI m_allocator;

  // Memory regions handed out by registerMemory() that have not been given back
  // to deregisterMemory(). A buffer registered with CK_BUFFER_NODEREG is never
  // deregistered by the application, so without this the region is still open
  // when exit() closes the device and fi_close(domain) fails with FI_EBUSY.
  std::mutex m_liveMrsMutex;
  std::unordered_set<void *> m_liveMrs;
  void deregisterAllMemory();
  void releaseRegion(mr_t mr);

  bool m_remote_free = true;  // off with +nomempool_remote_free

  // An operation LCI did not take (it answered retry m_postTries times, or
  // an AM larger than m_maxEager found m_rdvMax of them in flight already)
  // waits in m_pending, and the caller goes on. Each destination rank has its
  // own queue, oldest first, and an operation for a rank with a nonempty
  // queue joins it, so it cannot overtake the ones waiting. progress() posts
  // from the queues. See README.md, "Sends that LCI cannot take at once".
  struct PendingOp {
    enum Kind : uint8_t { AM, GET, PUT } kind;
    int rank;
    int dev;  // index of the device it is posted on
    const void *local_buf;
    size_t size;
    mr_t mr;
    CompHandler localComp;
    AmHandler remoteComp;   // AM
    void *user_context;
    uintptr_t remote_disp;  // GET, PUT
    lci::rmr_t rmr;         // GET, PUT
    // What LCI hands the completion callback; made at the first post
    // attempt and kept until LCI takes the operation.
    localCallbackArgs *args = nullptr;
  };
  enum class PostResult { posted, done, retry, locked, capped };
  size_t m_maxEager = 0;
  long m_rdvMax = 0;
  int m_postTries = 4;  // +lci_post_tries
  std::mutex m_pendingMutex;
  // Indexed by rank; a rank's queue is made when it is first needed and kept.
  std::vector<std::unique_ptr<std::deque<PendingOp>>> m_pending;
  // The ranks with a nonempty queue, in the order postPending() tries them
  std::deque<int> m_pendingRanks;
  // Read without the lock on the send path: operations waiting for each
  // rank, in all, and their bytes. A count drops only once one is posted.
  std::unique_ptr<std::atomic<uint32_t>[]> m_pendingOfRank;
  // Sizes the tables indexed by rank for the current number of ranks, empty.
  void resetRankTables();
#if RECONVERSE_LCI_RECONFIGURE
  void setPeers(const std::vector<char> &table, int numNodes, int nodeId);
  void meetNewPeers();
#endif
  // This process left the job (reconfigure): exit() waits for no other.
  bool m_left = false;
  alignas(CMI_CACHE_LINE_SIZE) std::atomic<size_t> m_nPending{0};
  std::atomic<size_t> m_pendingBytes{0};
  // Totals since start, written under m_pendingMutex; +lci_send_stats prints
  // them at exit
  size_t m_everQueued = 0, m_everQueuedBytes = 0, m_maxQueued = 0;
  bool m_sendStats = false;
  // +lci_send_stats: CmiWallTimer() at the last periodic line
  double m_lastReport = 0;
  bool m_signalInstalled = false;  // SIGUSR2 handler, with +lci_send_stats
  // One line about the queues; the caller holds m_pendingMutex.
  void reportQueues(const char *when);
  void reportIfRequested();
  PostResult postOp(PendingOp &op);
  void submit(PendingOp op);
  void enqueue(const PendingOp &op);
  void postPending();
  int getThreadLocalDeviceIndex();

  lci::device_t getThreadLocalDevice();
  lci::mr_t getDeviceMR(mr_t mr, int device_idx, char *why = nullptr,
                        size_t whyBytes = 0);
  bool registeredOn(mr_t mr, int dev, char *why, size_t whyBytes);
  // getDeviceMR for a transfer (what; message: an active message's buffer)
  // of mr's buffer on device dev; aborts if the network refused to register
  // it there
  lci::mr_t transferMR(mr_t mr, int dev, const char *what, bool message);
  [[noreturn]] void abortRefused(mr_t mr, int dev, const char *what,
                                 bool message, const char *why);
  bool progressDevice(int device_idx);
  // Progress the caller's device and, if different, the one it posts on.
  void progressForPost(int device_idx);
  int checkedDeviceIndex(uint32_t device_idx);
};

// The values of the LCI backend's command-line flags.
struct Args {
  int ndevices = 1;                 // +lci_ndevices
  bool remote_free = true;          // off with +nomempool_remote_free
  int poll_yields_to_mr = -1;       // +[no]lci_poll_yields_to_mr; -1: neither
  bool no_put_signal = false;       // +lci_no_put_signal
  bool put_signal_emulate = false;  // +lci_put_signal_emulate
  bool put_signal_verbose = false;  // +lci_put_signal_verbose
  bool have_max_rdv_sends = false;  // +lci_max_rdv_sends given
  int max_rdv_sends = 0;            // its value
  int post_tries = 4;               // +lci_post_tries
  bool send_stats = false;          // +lci_send_stats
};

// Removes the LCI backend's flags from argv and keeps their values for
// CommBackendLCI::init. comm_backend::init calls it before it learns the
// process count; later calls do nothing.
void parseArgs(char **argv);

// The number of processes in the job, from LCI's process-management bootstrap
// (LCT's PMI), without starting LCI or opening the network. The bootstrap
// stays open for lci::global_initialize, and closeBootstrap closes it; see
// doc/internals/comm-backend.md, "Startup".
int bootstrapNumProcesses();
void closeBootstrap();

// For a job of several processes, before LCI starts: raises the soft
// locked-memory limit to the hard limit, and if any process of the job is on
// a host with an RDMA device and a hard limit below what LCI registers, runs
// LCI over libfabric's tcp provider in every process, or returns false when
// this LCI cannot. Collective over the bootstrap bootstrapNumProcesses opened;
// see doc/internals/comm-backend.md, "Locked memory".
bool prepareLockedMemory();

} // namespace lci_impl
} // namespace comm_backend

#endif // RECONVERSE_COMM_BACKEND_LCI_H
