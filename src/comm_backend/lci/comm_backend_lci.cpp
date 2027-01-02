#include "mempool.h"
#include "lci.hpp"
#include "lct.h"
#include "comm_backend/lci/comm_backend_lci.h"
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <strings.h>
#include <sys/resource.h>
#include <unistd.h>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>
#if CMK_CUDA
#include <cuda.h>
#include <cuda_runtime.h>
#elif CMK_HIP
#include <hip/hip_runtime.h>
#endif

CpvDeclare(mempool_type*, mempool);

namespace comm_backend {
namespace lci_impl {

namespace detail {
struct ThreadContext {
  int thread_id;
  int device_idx;
  lci::device_t tls_device;
  // The first thread of each device: progress() only polls the caller's own
  // device, so a device none of whose threads poll is never progressed
  bool device_poller;
};

thread_local ThreadContext g_thread_context;

// Set while a thread is inside lci::progress_x(), i.e. possibly in a
// completion callback, with its device's progress lock held. An operation
// issued then is tried once and queued if LCI does not take it: a retry loop
// could not poll the device.
thread_local bool g_in_progress_callback = false;

// Set while a thread is in postPending(), so that an operation issued by a
// completion handler it calls does not start another pass.
thread_local bool g_in_post_pending = false;

// Rendezvous AMs posted and not yet completed (CommBackendLCI::m_rdvMax).
alignas(CMI_CACHE_LINE_SIZE) std::atomic<long> g_rdv_inflight{0};
// The same count for each destination rank, for the queue report.
std::unique_ptr<std::atomic<uint32_t>[]> g_rdv_of_rank;

static void rdvInflightAdd(int rank) {
  g_rdv_of_rank[rank].fetch_add(1, std::memory_order_relaxed);
}
static void rdvInflightSub(int rank) {
  g_rdv_inflight.fetch_sub(1, std::memory_order_relaxed);
  g_rdv_of_rank[rank].fetch_sub(1, std::memory_order_relaxed);
}

// Where exit() is, and the local completions that ran while it waited for
// the devices to drain and after (in barrier() or free_device);
// +lci_send_stats prints both counts. On its own cache line.
struct alignas(CMI_CACHE_LINE_SIZE) ExitDrain {
  enum Phase { running, draining, drained };
  std::atomic<int> phase{running};
  std::atomic<long> during{0}, after{0};
};
ExitDrain g_exit_drain;
static void countExitCompletion() {
  int phase = g_exit_drain.phase.load(std::memory_order_relaxed);
  if (phase == ExitDrain::draining)
    g_exit_drain.during.fetch_add(1, std::memory_order_relaxed);
  else if (phase == ExitDrain::drained)
    g_exit_drain.after.fetch_add(1, std::memory_order_relaxed);
}
} // namespace detail

std::vector<CompHandler> g_handlers;

// Set by SIGUSR2 (handled with +lci_send_stats); the next progress() of the
// process prints its send queues.
static std::atomic<bool> g_report_requested{false};
#ifndef _WIN32
static void reportSignalHandler(int) {
  g_report_requested.store(true, std::memory_order_relaxed);
}
#endif

struct localCallbackArgs {
  CompHandler handler;
  void *user_context;
  bool rdv = false;  // a rendezvous AM, counted in g_rdv_inflight
  int rank = 0;      // its destination
};

void localCallback(lci::status_t status) {
  auto args = reinterpret_cast<localCallbackArgs *>(status.get_user_context());
  auto handler = args->handler;
  auto user_context = args->user_context;
  if (args->rdv) detail::rdvInflightSub(args->rank);
  detail::countExitCompletion();
  delete args;
  handler({status.get_buffer(), status.get_size(), user_context});
}

void remoteCallback(lci::status_t status) {
  auto am_handler = static_cast<AmHandler>(status.get_tag());
  auto handler = g_handlers[am_handler];
  handler({status.get_buffer(), status.get_size(), nullptr});
}

// For alloc_mempool_block, which the mempool calls without a backend.
static CommBackendLCI *g_lci_backend = nullptr;

// The target side of issueRputSignal: one per kind and local rank, registered
// as an rcomp. A handler comp would not do, since LCI gives its callback the
// status only (no context), so this is a completion object of its own, which
// LCI allows (comp_impl_t::signal), and it knows its kind and rank.
class PutSignalComp : public lci::comp_impl_t {
public:
  PutSignalComp(PutSignalHandler handler, void *ctx, int dest_rank,
                AllocatorLCI *allocator)
      : m_handler(handler), m_ctx(ctx), m_dest_rank(dest_rank),
        m_allocator(allocator) {}

  void signal(lci::status_t status) override {
    // With a buffer, the signal came as a message: LCI's emulation, or
    // +lci_put_signal_emulate. The message is empty (AllocatorLCI's shared
    // empty buffer), and LCI reports its source. A write with immediate data
    // has no buffer, and LCI reports neither its source nor its length: the
    // ibv and ofi pollers leave the rank of a remote write at 0 and its
    // length unset (progress_remote_write).
    void *buf = status.get_buffer();
    int src_rank = buf != nullptr ? status.get_rank() : -1;
    size_t size = buf != nullptr ? 0 : status.get_size();
    if (buf != nullptr) m_allocator->deallocate(buf);
    m_handler(m_ctx, m_dest_rank, static_cast<uint16_t>(status.get_tag()),
              src_rank, size);
  }

private:
  PutSignalHandler m_handler;
  void *m_ctx;
  int m_dest_rank;
  AllocatorLCI *m_allocator;
};

// +lci_put_signal_emulate: the put has completed, so send its signal.
struct EmulatedSignalArgs {
  CompHandler localComp;
  void *user_context;
  int rank;
  int dev;
  lci::rcomp_t rcomp;
  uint16_t signal;
};

void emulatedSignalPutDone(lci::status_t status) {
  auto args = static_cast<EmulatedSignalArgs *>(status.get_user_context());
  detail::countExitCompletion();
  g_lci_backend->sendEmulatedSignal(args->rank, args->dev, args->rcomp,
                                    args->signal);
  CompHandler handler = args->localComp;
  void *user_context = args->user_context;
  delete args;
  handler({status.get_buffer(), status.get_size(), user_context});
}

// What an mr_t from registerMemory() points to: the buffer, and one LCI
// registration per device, each made the first time a transfer asks for that
// device (getDeviceMR); none for a region of 0 bytes. A transfer reads one
// device's registration on each side, the device the buffer's owner exported
// (see WireRMR), so registering on every device up front cost +lci_ndevices
// registrations per buffer where one or two were used. A device whose
// registration LCI refused stays null, and the next request tries again.
struct LazyMR {
  void *addr;
  size_t size;
  std::unique_ptr<std::atomic<lci::mr_impl_t *>[]> slots; // null: not yet

  LazyMR(void *addr_, size_t size_, size_t ndevices)
      : addr(addr_), size(size_),
        slots(new std::atomic<lci::mr_impl_t *>[ndevices]) {
    for (size_t i = 0; i < ndevices; i++)
      slots[i].store(nullptr, std::memory_order_relaxed);
  }
};

// LCI threw from a post: it could not register a buffer that came without a
// registration (a refused registration of host memory).
// A get or put (rdma) can run without one-sided transfers: +nordma.
[[noreturn]] void abortPostFailed(const char *what, const void *buf,
                                  size_t size, int rank,
                                  const std::runtime_error &e, bool rdma) {
  CmiAbort("LCI backend: posting %s of %zu bytes at %p to process %d "
           "failed: %s%s\n", what, size, buf, rank, e.what(),
           rdma ? "; run with +nordma, which carries it in messages" : "");
}

// The longest stretch progressDevice leaves a device unpolled for
// registrations, so that a run of overlapping ones cannot keep it unpolled.
constexpr int64_t kMRWaitLimitNs = 1000 * 1000;

static int64_t steadyNs() {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

// Counts a registration or deregistration on a device while it runs; does
// nothing given null. Never held across progress(): the thread's own poll
// would skip the device.
class MRCallScope {
public:
  explicit MRCallScope(DeviceMRCalls *calls) : m_calls(calls) {
    if (m_calls) m_calls->count.fetch_add(1, std::memory_order_relaxed);
  }
  ~MRCallScope() {
    if (m_calls && m_calls->count.fetch_sub(1, std::memory_order_relaxed) == 1)
      m_calls->givingWaySince.store(0, std::memory_order_relaxed);
  }

private:
  DeviceMRCalls *m_calls;
};

void *alloc_mempool_block(size_t *size, void **mem_hndl, int expand_flag)
{
    size_t alloc_size =  expand_flag ? mempool_options.mempool_expand_size : mempool_options.mempool_init_size;
    if (*size < alloc_size) *size = alloc_size;
    if (*size > mempool_options.mempool_max_size)
    {
        CmiPrintf("Error: there is attempt to allocate memory block with size %ld which is greater than the maximum mempool allowed %lld.\n"
                  "Please increase the maximum mempool size by using +ofi-mempool-max-size\n",
                  *size, mempool_options.mempool_max_size);
        CmiAbort("alloc_mempool_block");
    }

    void *pool = NULL;
    if (posix_memalign(&pool, ALIGNBUF, *size) != 0 || pool == NULL)
    {
        CmiAbort("alloc_mempool_block: posix_memalign failed");
    }
    // Keep the registration handle so the block can be deregistered at teardown.
    *mem_hndl = g_lci_backend->registerMemoryAllDevices(pool, *size);
    return pool;
}

// Set by exit() once deregisterAllMemory() has released every registration,
// the pool blocks' included; the pools are destroyed after that, and their
// handles are stale by then.
static bool g_pool_mrs_released = false;

void free_mempool_block(void *ptr, void* mem_hndl)
{
    // Deregister the MR before releasing the host pages it covers.
    if (mem_hndl != NULL && !g_pool_mrs_released)
        deregisterMemory((mr_t) mem_hndl);
    // Use ::free explicitly: unqualified `free` here resolves to comm_backend::free,
    // which expects a CmiChunkHeader-prefixed user pointer. This function receives
    // a raw posix_memalign block, so we need the C standard library free.
    ::free(ptr);
}

void CommBackendLCI::init_mempool()
{
  CpvInitialize(mempool_type*, mempool);

  CpvAccess(mempool) = mempool_init(mempool_options.mempool_init_size,
    alloc_mempool_block,
    free_mempool_block,
    mempool_options.mempool_max_size);
}

// A message's data is ALIGNBUF bytes into its allocation, a pool slot or an
// out-of-pool buffer, so it is CMI_ALLOC_ALIGN-aligned
// (doc/internals/comm-backend.md, "Message memory layout").
void* CommBackendLCI::malloc(int n_bytes)
{
  char *msg = NULL;
  size_t size = n_bytes + sizeof(CmiChunkHeader);
  if (size <= mempool_options.mempool_lb_size)
  {
    CmiAbort("OFI pool lower boundary violation");
  }
  else
  {
    n_bytes=ALIGN64(n_bytes);
    if( n_bytes < BIG_MSG)
      {
        // Layout: [mempool_header][unused][CmiChunkHeader][data]. res is the
        // slot + sizeof(mempool_header).
        char *res = (char *)mempool_malloc(CpvAccess(mempool),
                                           ALIGNBUF - sizeof(mempool_header) + n_bytes, 1);
        if (res)
        {
          msg = res - sizeof(mempool_header) + ALIGNBUF;
          // Record the pool block's registration handle in the chunk header so
          // inter-node sends pass a valid MR to LCI. Otherwise MRFIELD(msg) reads
          // uninitialized bytes from a reused slot and getDeviceMR()
          // dereferences a garbage pointer.
          MRFIELD(msg) = GetMemHndl(res);
        }
      }
    else
      {
        // Layout: [unused][CmiChunkHeader][data], registered on its own
        size_t alloc_bytes = ALIGNBUF + n_bytes;
        char *res;
        if (posix_memalign((void **)&res, ALIGNBUF, alloc_bytes) != 0)
          res = NULL;
        if (res)
        {
          msg = res + ALIGNBUF;
          MRFIELD(msg) = registerMemory(res, alloc_bytes);
        }
      }
    }

  if (!msg) CmiAbort("LrtsAlloc");
  return msg;
}

void CommBackendLCI::free(void *msg)
{
  size_t size = static_cast<size_t>(SIZEFIELD((char *)msg));
  if (size <= mempool_options.mempool_lb_size)
    CmiAbort("LCI: mempool lower boundary violation");
  else
    size = ALIGN64(size);
  char *base = (char *)msg - ALIGNBUF;
  if(size>=BIG_MSG)
  {
    deregisterMemory((mr_t)MRFIELD(msg));
    ::free(base);
  }
  else
  {
    // What mempool_malloc returned. A block of another PE's pool (a receive
    // buffer this PE did not drain, a message another PE allocated) goes back
    // without taking that pool's lock
    char *aligned_addr = base + sizeof(mempool_header);
    if (m_remote_free) {
      mempool_type* owner = mempool_owner(aligned_addr);
      if (owner != CpvAccess(mempool)) {
        mempool_free_remote(owner, aligned_addr);
        return;
      }
    }
    mempool_free_thread(aligned_addr);
  }
}

static Args g_args;
static bool g_args_parsed = false;

// The total packet number is kept at least twice the total preposted
// receives, with at least 1024 preposted receives per device; the number of
// packets grows if needed.
static void adjustPacketCounts(int num_devices, size_t &npackets,
                               size_t &net_max_recvs) {
  if (net_max_recvs * num_devices > npackets / 2) {
    net_max_recvs = npackets / 2 / num_devices;
    if (net_max_recvs < 1024) {
      net_max_recvs = 1024;
      npackets = 1024 * num_devices * 2;
    }
  }
}

void parseArgs(char **argv) {
  if (g_args_parsed) return;
  g_args_parsed = true;
  Args &a = g_args;
  CmiGetArgInt(argv, "+lci_ndevices", &a.ndevices);
  // On unless +nomempool_remote_free; +mempool_remote_free is still accepted,
  // from launch lines written before it was the default.
  CmiGetArgFlagDesc(argv, "+mempool_remote_free",
      "free blocks of another PE's message pool through a lock-free list it drains, not under its lock (default)");
  a.remote_free = !CmiGetArgFlagDesc(argv, "+nomempool_remote_free",
      "free blocks of another PE's message pool under its lock");
  if (CmiGetArgFlagDesc(argv, "+lci_poll_yields_to_mr",
                        "leave a device unpolled while memory is registered "
                        "on it, except for one poll per ms (default on macOS "
                        "with OFI)"))
    a.poll_yields_to_mr = 1;
  if (CmiGetArgFlagDesc(argv, "+nolci_poll_yields_to_mr",
                        "poll a device while memory is registered on it"))
    a.poll_yields_to_mr = 0;
  a.no_put_signal = CmiGetArgFlagDesc(argv, "+lci_no_put_signal",
                                      "do not use LCI put with remote "
                                      "completion for a put with signal");
  a.put_signal_emulate = CmiGetArgFlagDesc(
      argv, "+lci_put_signal_emulate",
      "carry the signal of a put with signal in a zero-length message after "
      "the put completes, as LCI does on networks without write with "
      "immediate data");
  a.put_signal_verbose = CmiGetArgFlagDesc(
      argv, "+lci_put_signal_verbose", "report how a put's signal travels");
  a.have_max_rdv_sends = CmiGetArgIntDesc(
      argv, "+lci_max_rdv_sends", &a.max_rdv_sends,
      "rendezvous-size sends a process keeps in flight; the rest wait their "
      "turn (default: half the LCI packets that are not preposted receives)");
  CmiGetArgIntDesc(argv, "+lci_post_tries", &a.post_tries,
                   "attempts to hand LCI a send, with progress in between, "
                   "before it is queued and the PE goes on (default: 4)");
  a.send_stats = CmiGetArgFlagDesc(argv, "+lci_send_stats",
      "each process that queued sends prints how many: at exit, and every 10 "
      "seconds while any are queued");
}

void CommBackendLCI::init(char **argv) {
  parseArgs(argv);
  const Args &args = g_args;
  int num_devices = args.ndevices;
  CmiAssert(num_devices >= 1);
  m_remote_free = args.remote_free;

  // Slingshot (cxi): hardware RX matching aborts once NIC list entries run out
  // ("LE resources not recovered"); hybrid falls back to software matching.
  setenv("FI_CXI_RX_MATCH_MODE", "hybrid", 0);
  // cxi sends a message larger than FI_CXI_RDZV_THRESHOLD plus
  // FI_CXI_RDZV_GET_MIN (18433 bytes by default) with a rendezvous of its own,
  // which made an eager LCI message above that 2-3 us slower on Delta (issue
  // #334). An eager LCI message fits in a packet, so with packets larger than
  // 16 KiB the threshold is raised to the packet size, unless the environment
  // already sets it. cxi reads it during lci::global_initialize() (LCI's OFI
  // probe), before LCI's attributes can be asked for, so the packet size is
  // read here the way LCI reads it.
  // cxi reads its variables once per process, so neither setting here has an
  // effect if another library (Cray MPICH's MPI_Init, say) started libfabric
  // first.
  const char *packetSizeEnv = getenv("LCI_ATTR_PACKET_SIZE");
  int packetSize = packetSizeEnv ? atoi(packetSizeEnv) : LCI_PACKET_SIZE_DEFAULT;
  const char *rdzvThresholdEnv = getenv("FI_CXI_RDZV_THRESHOLD");
  std::string lowRdzvThreshold;  // set when the environment's value is below the packet size
  if (packetSize > 16384) {
    if (rdzvThresholdEnv == nullptr)
      setenv("FI_CXI_RDZV_THRESHOLD", std::to_string(packetSize).c_str(), 0);
    else if (atol(rdzvThresholdEnv) < packetSize)
      lowRdzvThreshold = rdzvThresholdEnv;
  }

  lci::global_initialize();
  if (!lowRdzvThreshold.empty() && lci::get_rank_me() == 0)
    CmiPrintf("Reconverse> Warning: FI_CXI_RDZV_THRESHOLD=%s is below the LCI "
              "packet size (%d), so eager LCI messages larger than it plus "
              "FI_CXI_RDZV_GET_MIN use cxi's slower rendezvous (issue #334). "
              "Unset it to let reconverse raise it to the packet size.\n",
              lowRdzvThreshold.c_str(), packetSize);
  auto g_attr = lci::get_g_default_attr();
  // On OFI, libfabric caches registrations itself, and its memhooks monitor
  // replaces the munmap/madvise hooks LCI's cache relies on, so that cache
  // keeps stale registrations (cxil_map failures, stalled transfers).
  // LCI_ATTR_USE_REG_CACHE still overrides this.
  if (g_attr.backend == lci::attr_backend_t::ofi && g_attr.use_reg_cache &&
      getenv("LCI_ATTR_USE_REG_CACHE") == nullptr)
    g_attr.use_reg_cache = false;
  adjustPacketCounts(num_devices, g_attr.npackets, g_attr.net_max_recvs);
  // SMP mode has multiple PE threads per node sharing one device. The CXI
  // provider is not thread-safe without FI_THREAD_SAFE, so enable LCI's
  // built-in per-device trylock for all OFI operations.
  g_attr.ofi_lock_mode = lci::LCI_NET_TRYLOCK_SEND |
                         lci::LCI_NET_TRYLOCK_RECV |
                         lci::LCI_NET_TRYLOCK_POLL;
  lci::set_g_default_attr(g_attr);

  lci::g_runtime_init_x().alloc_default_device(false)();
  m_devices.resize(num_devices);
  m_progress_locks = std::vector<PaddedLock>(num_devices);
  m_mr_calls = std::vector<DeviceMRCalls>(num_devices);
#ifdef __APPLE__
  m_poll_yields_to_mr = g_attr.backend == lci::attr_backend_t::ofi;
#endif
  if (args.poll_yields_to_mr >= 0)
    m_poll_yields_to_mr = args.poll_yields_to_mr == 1;
  for (int i = 0; i < num_devices; i++) {
    m_devices[i] = lci::alloc_device();
    m_progress_locks[i].v.store(false, std::memory_order_relaxed);
  }

  m_local_comp = lci::alloc_handler(localCallback);
  m_remote_comp = lci::alloc_handler(remoteCallback);
  m_rcomp = lci::register_rcomp(m_remote_comp);
  lci::set_allocator(&m_allocator);
  // Put with signal: the 16-bit signal is the put's tag, which with the rcomp
  // has to fit LCI's immediate data (a larger tag goes in the payload, which a
  // put cannot carry). The rcomps are checked as each kind registers them.
  // Every process decides alike: same provider, attributes and arguments.
  {
    bool off = args.no_put_signal;
    m_put_signal_emulate = args.put_signal_emulate;
    bool verbose = args.put_signal_verbose;
    bool native = lci::get_default_net_context().get_attr_support_putimm();
    m_put_signal_native = native;
    m_put_signal_capable =
        !off && lci::get_g_runtime().get_attr_max_imm_tag() >= UINT16_MAX;
    m_emulated_signal_comp = lci::alloc_handler(emulatedSignalPutDone);
    if (verbose && lci::get_rank_me() == 0)
      CmiPrintf("Reconverse> put with signal: %s\n",
                !m_put_signal_capable
                    ? "off in the LCI backend (CmiIssueRputSignal sends the "
                      "data and the signal in one message)"
                : m_put_signal_emulate
                    ? "write, then a zero-length message (+lci_put_signal_emulate)"
                : native ? "write with immediate data"
                         : "write, then a zero-length message (LCI's emulation: "
                           "the provider has no write with immediate data)");
  }

  // Rendezvous sends in flight may hold half of the packets the posted
  // receives do not, so the receives can always be reposted (see issueAm).
  m_maxEager = lci::get_max_bcopy_size();
  m_rdvMax = ((long)g_attr.npackets -
              (long)g_attr.net_max_recvs * num_devices) / 2;
  if (args.have_max_rdv_sends) m_rdvMax = args.max_rdv_sends;
  if (m_rdvMax < 1) m_rdvMax = 1;
  m_postTries = args.post_tries;
  if (m_postTries < 1) m_postTries = 1;
  m_sendStats = args.send_stats;
#ifndef _WIN32
  // With +lci_send_stats, SIGUSR2 asks for the queue line, unless the program
  // uses the signal. exit() puts the default action back.
  struct sigaction old;
  if (m_sendStats && sigaction(SIGUSR2, nullptr, &old) == 0 &&
      !(old.sa_flags & SA_SIGINFO) && old.sa_handler == SIG_DFL) {
    struct sigaction sa {};
    sa.sa_handler = reportSignalHandler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESTART;
    m_signalInstalled = sigaction(SIGUSR2, &sa, nullptr) == 0;
  }
#endif
  resetRankTables();
  g_lci_backend = this;
  barrier();
}

void CommBackendLCI::resetRankTables() {
  const int n = lci::get_rank_n();
  m_pending.clear();
  m_pending.resize(n);
  detail::g_rdv_of_rank.reset(new std::atomic<uint32_t>[n]);
  m_pendingOfRank.reset(new std::atomic<uint32_t>[n]);
  for (int i = 0; i < n; i++) {
    detail::g_rdv_of_rank[i].store(0, std::memory_order_relaxed);
    m_pendingOfRank[i].store(0, std::memory_order_relaxed);
  }
}

// The PMI abort reaches the process manager (Slurm's PMI2/PMIx, mpirun), which
// then ends the other ranks; without it they spin until the job's time limit
// (issue #285). lcrun's file bootstrap has no manager: there lcrun itself
// kills the peers when a process exits with a failure status.
void CommBackendLCI::abortAll(int exit_code, const char *msg) {
#ifdef LCT_PMI_HAS_ABORT
  if (LCT_pmi_initialized()) LCT_pmi_abort(exit_code, msg);
#else
  (void)exit_code;
  (void)msg;
#endif
}

void CommBackendLCI::exit() {
  detail::g_exit_drain.phase.store(detail::ExitDrain::draining,
                                   std::memory_order_relaxed);
  if (m_sendStats && m_poll_yields_to_mr) {
    unsigned long long skipped = 0, overLimit = 0;
    std::string perDevice;
    for (const DeviceMRCalls &c : m_mr_calls) {
      uint64_t n = c.skipped.load(std::memory_order_relaxed);
      skipped += n;
      overLimit += c.overLimit.load(std::memory_order_relaxed);
      perDevice += " " + std::to_string(n);
    }
    CmiError("Reconverse> LCI, process %d: %llu polls skipped while memory "
             "was registered [per device:%s]; %llu polls made after %lld us "
             "of skipping\n",
             lci::get_rank_me(), skipped, perDevice.c_str(), overLimit,
             (long long)(kMRWaitLimitNs / 1000));
  }
  // Operations still queued (ConverseExit's flushSends gave up, or they were
  // issued after it) are dropped and reported. A message's buffer goes back
  // to its owner; a get or put has no completion to report, so its handler
  // is not called.
  std::vector<PendingOp> dropped;
  {
    std::lock_guard<std::mutex> lock(m_pendingMutex);
    if (m_sendStats && m_everQueued != 0) reportQueues("at exit");
    size_t kinds[3] = {0, 0, 0};
    for (int rank : m_pendingRanks) {
      for (const PendingOp &op : *m_pending[rank]) {
        kinds[op.kind]++;
        dropped.push_back(op);
      }
      m_pending[rank]->clear();
      m_pendingOfRank[rank].store(0, std::memory_order_relaxed);
    }
    if (!dropped.empty())
      CmiError("Reconverse> Warning: process %d shuts its network layer "
               "down with %zu operations (%zu bytes) that were never handed "
               "to the network and are dropped: %zu messages, %zu gets, %zu "
               "puts, for %zu destination processes\n",
               lci::get_rank_me(), dropped.size(),
               m_pendingBytes.load(std::memory_order_relaxed),
               kinds[PendingOp::AM], kinds[PendingOp::GET],
               kinds[PendingOp::PUT], m_pendingRanks.size());
    m_pendingRanks.clear();
    m_nPending.store(0, std::memory_order_relaxed);
    m_pendingBytes.store(0, std::memory_order_relaxed);
  }
  for (const PendingOp &op : dropped) {
    delete op.args;
    if (op.kind == PendingOp::AM)
      op.localComp({op.local_buf, op.size, op.user_context});
  }
#ifndef _WIN32
  if (m_signalInstalled) {
    struct sigaction now;
    if (sigaction(SIGUSR2, nullptr, &now) == 0 &&
        !(now.sa_flags & SA_SIGINFO) && now.sa_handler == reportSignalHandler)
      signal(SIGUSR2, SIG_DFL);
    m_signalInstalled = false;
  }
#endif
  // No process may release its registrations (deregisterAllMemory) while a
  // peer's operation may still use them, so each process polls until LCI
  // reports every device drained (nothing it posted pending or in a backlog)
  // and its queue empty, then meets the others at the barrier. Limit: README,
  // Exit. This thread has run exitThread, so progress() polls every device.
  // The barrier makes exit() collective, but adds no new condition: its
  // callers are CmiNodeTeardown on rank 0, reached from ConverseExit or
  // ConverseInteropFinalize after ConverseExit's barrier, which every process
  // must already reach, and CmiStartupExit, which every process reaches at
  // the same point of startup when the run is refused. A process that dies
  // between that barrier and this one leaves the others waiting here, unless
  // the launcher ends them when one process dies.
  auto drained = [&] {
    for (auto &d : m_devices)
      if (lci::test_drained_x().device(d)().is_retry()) return false;
    return true;
  };
  const int me = lci::get_rank_me();
  // Reports what is still pending every kDrainReportSeconds, as flushSends
  // does; the report decides nothing.
  const double kDrainReportSeconds = 60.0;
  double lastReport = CmiWallTimer();
  for (unsigned long iter = 1;
       !drained() || m_nPending.load(std::memory_order_acquire) > 0; iter++) {
    progress();
    if (iter % 1024 == 0 && CmiWallTimer() - lastReport > kDrainReportSeconds) {
      std::string perDevice;
      for (auto &d : m_devices)
        perDevice +=
            lci::test_drained_x().device(d)().is_retry() ? " no" : " yes";
      CmiError("Reconverse> LCI exit, process %d: still waiting for the "
               "network to drain [drained per device:%s]; %zu operations "
               "queued\n",
               me, perDevice.c_str(), m_nPending.load(std::memory_order_relaxed));
      lastReport = CmiWallTimer();
    }
  }
  detail::g_exit_drain.phase.store(detail::ExitDrain::drained,
                                   std::memory_order_relaxed);
  if (!m_left) barrier();
  // Drop any still-registered memory regions before tearing the devices down;
  // an open region makes fi_close(domain) fail with FI_EBUSY. This supersedes
  // the reconverse_lci_cache_amd workaround of skipping free_device entirely.
  // The mempool blocks are registered through registerMemory too, so this
  // covers them; free_mempool_block below must not deregister them again.
  deregisterAllMemory();
  g_pool_mrs_released = true;
  for (auto device : m_devices) {
    lci::free_device(&device);  // drains and completes what is still posted
  }
  m_devices.clear();
  if (m_sendStats)
    CmiError("Reconverse> LCI exit, process %d: %ld completions during the "
             "drain, %ld completions after the drain\n",
             me, detail::g_exit_drain.during.load(std::memory_order_relaxed),
             detail::g_exit_drain.after.load(std::memory_order_relaxed));
  lci::free_comp(&m_local_comp);
  lci::free_comp(&m_remote_comp);
  lci::free_comp(&m_emulated_signal_comp);
  for (int k = 0; k < m_num_put_signal_kinds.load(); k++) {
    PutSignalKind *kind = m_put_signal_kinds[k].exchange(nullptr);
    for (lci::comp_t &comp : kind->comps)
      lci::free_comp(&comp);
    delete kind;
  }
  m_num_put_signal_kinds.store(0);
  lci::g_runtime_fina();
  lci::global_finalize();
  closeBootstrap();

  // Only now, with no network progress left anywhere, release every PE's
  // mempool. Until this point any thread's progress() may still complete a
  // send (CommLocalHandler frees the buffer into the sender's pool) or land a
  // receive (LCI allocates the buffer with CmiAlloc, i.e. from the polling
  // thread's pool), so no pool may go away while the devices are up. Rank 0
  // does it for all ranks; the others have run exitThread and no longer poll
  // (parked in ConverseExit, or, in return-on-exit mode, exited and joined).
  // ConverseInit also calls this when it refuses the run, before the per-rank
  // table of pools exists.
  if (CMK_TAG(Cpv_addr_, mempool) == nullptr) return;
  for (int r = 0; r < CmiMyNodeSize(); r++) {
    mempool_type *&pool = CpvAccessOther(mempool, r);
    if (pool != NULL) {
      mempool_destroy(pool);
      pool = NULL;
    }
  }
}

void CommBackendLCI::initThread(int thread_id, int num_threads) {
  detail::g_thread_context.thread_id = thread_id;
  int nthreads_per_device =
      (num_threads + m_devices.size() - 1) / m_devices.size();
  int device_id = thread_id / nthreads_per_device;
  CmiAssert(device_id < m_devices.size());
  detail::g_thread_context.device_idx = device_id;
  detail::g_thread_context.tls_device = m_devices[device_id];
  detail::g_thread_context.device_poller = thread_id % nthreads_per_device == 0;
}

void CommBackendLCI::exitThread() {
  // This PE's mempool is NOT destroyed here: completions processed later by
  // another thread's progress() still allocate from and free into it (see
  // exit()). Destroying it here freed buffers of in-flight sends and receive
  // buffers under LCI: SIGSEGV in CmiFree / CommRemoteHandler <- progress <-
  // ConverseExit, seen after broadcast-heavy runs and in tests/exit_inflight.
  detail::g_thread_context.tls_device = lci::device_t();
  detail::g_thread_context.device_idx = -1;
  detail::g_thread_context.thread_id = -1;
}

int CommBackendLCI::getMyNodeId() { return lci::get_rank_me(); }

int CommBackendLCI::getNumNodes() { return lci::get_rank_n(); }

static bool g_bootstrap_open = false;

int bootstrapNumProcesses() {
  if (!g_bootstrap_open) {
    LCT_init();
    LCT_pmi_initialize();
    g_bootstrap_open = true;
  }
  return LCT_pmi_get_size();
}

void closeBootstrap() {
  if (!g_bootstrap_open) return;
  g_bootstrap_open = false;
  LCT_pmi_finalize();
  LCT_fina();
}

// True if the host has an RDMA device (InfiniBand or RoCE).
static bool hostHasRdmaDevice() {
  DIR *d = opendir("/sys/class/infiniband");
  if (d == nullptr) return false;
  bool found = false;
  for (struct dirent *e; !found && (e = readdir(d)) != nullptr;)
    found = e->d_name[0] != '.';
  closedir(d);
  return found;
}

// An LCI attribute from the environment, as LCI reads it, or def.
static size_t lciAttrFromEnv(const char *name, size_t def) {
  const char *v = getenv(name);
  return v != nullptr ? (size_t)atoi(v) : def;
}

// The memory LCI registers for its packets: the packet pool, on every device.
static unsigned long long packetMemoryBytes() {
  size_t npackets = lciAttrFromEnv("LCI_ATTR_NPACKETS", LCI_PACKET_NUM_DEFAULT);
  size_t max_recvs =
      lciAttrFromEnv("LCI_ATTR_NET_MAX_RECVS", LCI_BACKEND_MAX_RECVS_DEFAULT);
  size_t packet_size =
      lciAttrFromEnv("LCI_ATTR_PACKET_SIZE", LCI_PACKET_SIZE_DEFAULT);
  adjustPacketCounts(g_args.ndevices, npackets, max_recvs);
  return (unsigned long long)npackets * packet_size * g_args.ndevices;
}

bool prepareLockedMemory() {
  struct rlimit rl;
  bool have = getrlimit(RLIMIT_MEMLOCK, &rl) == 0;
  if (have && rl.rlim_cur != rl.rlim_max) {
    rl.rlim_cur = rl.rlim_max;
    setrlimit(RLIMIT_MEMLOCK, &rl);
  }
  const unsigned long long needed = packetMemoryBytes();
  bool low = have && rl.rlim_max != RLIM_INFINITY && rl.rlim_max < needed &&
             hostHasRdmaDevice();
  // Every process publishes "-", or "<hard limit in KB>:<host name>", and
  // reads every other's.
  int rank = LCT_pmi_get_rank(), size = LCT_pmi_get_size();
  char key[LCT_PMI_STRING_LIMIT + 1], value[LCT_PMI_STRING_LIMIT + 1];
  char host[64] = "?";
  gethostname(host, sizeof(host) - 1);
  snprintf(key, sizeof(key), "reconverse_memlock_%d", rank);
  if (low)
    snprintf(value, sizeof(value), "%lu:%s",
             (unsigned long)(rl.rlim_max / 1024), host);
  else
    snprintf(value, sizeof(value), "-");
  LCT_pmi_publish(key, value);
  LCT_pmi_barrier();
  int nlow = 0;
  char first[LCT_PMI_STRING_LIMIT + 1] = "";
  for (int r = 0; r < size; r++) {
    snprintf(key, sizeof(key), "reconverse_memlock_%d", r);
    LCT_pmi_getname(r, key, value);
    if (strcmp(value, "-") == 0) continue;
    if (nlow++ == 0) snprintf(first, sizeof(first), "%s", value);
  }
  if (nlow == 0) return true;
  unsigned long kb = 0;
  char where[LCT_PMI_STRING_LIMIT + 1] = "?";
  sscanf(first, "%lu:%255s", &kb, where);
  const char *backend = getenv("LCI_ATTR_BACKEND");
#ifdef LCI_BACKEND_ENABLE_OFI
  bool ofi = backend == nullptr || strcasecmp(backend, "ofi") == 0;
#else
  bool ofi = false;
#endif
  if (!ofi) {
    if (rank == 0)
      CmiError(
          "Reconverse> Error: %d of %d processes may lock at most %lu KB of "
          "memory (ulimit -l; first on %s), and LCI registers %llu KB for its "
          "packets over InfiniBand or RoCE. %s, so there is no TCP to fall "
          "back to. Raise the hard limit, e.g. to unlimited by memlock in "
          "/etc/security/limits.d for processes started over ssh.\n",
          nlow, size, kb, where, needed / 1024,
          backend != nullptr ? "LCI_ATTR_BACKEND selects LCI's ibv backend"
                             : "This build's LCI has no ofi backend");
    return false;
  }
  // Every process uses LCI's ofi backend; a set FI_PROVIDER is the user's
  // choice of provider.
  if (backend == nullptr) setenv("LCI_ATTR_BACKEND", "ofi", 1);
  const char *provider = getenv("FI_PROVIDER");
  if (provider == nullptr) setenv("FI_PROVIDER", "tcp", 1);
  if (rank == 0 && provider != nullptr)
    fprintf(stderr,
            "Reconverse> Warning: %d of %d processes may lock at most %lu KB "
            "of memory (ulimit -l; first on %s), less than the %llu KB LCI "
            "registers for its packets over InfiniBand or RoCE. LCI runs over "
            "libfabric (LCI_ATTR_BACKEND=ofi) with the provider FI_PROVIDER=%s "
            "names; one that registers memory will fail.\n",
            nlow, size, kb, where, needed / 1024, provider);
  else if (rank == 0)
    fprintf(stderr,
            "Reconverse> Warning: %d of %d processes may lock at most %lu KB "
            "of memory (ulimit -l; first on %s), less than the %llu KB LCI "
            "registers for its packets over InfiniBand or RoCE, so LCI runs "
            "over libfabric's tcp provider (LCI_ATTR_BACKEND=ofi, "
            "FI_PROVIDER=tcp). For InfiniBand, raise the hard limit, e.g. to "
            "unlimited by memlock in /etc/security/limits.d for processes "
            "started over ssh. Set FI_PROVIDER to choose the provider "
            "yourself.\n",
            nlow, size, kb, where, needed / 1024);
  return true;
}

AmHandler CommBackendLCI::registerAmHandler(CompHandler handler) {
  g_handlers.push_back(handler);
  return g_handlers.size() - 1;
}

int CommBackendLCI::getThreadLocalDeviceIndex() {
  return detail::g_thread_context.tls_device.is_empty()
             ? 0
             : detail::g_thread_context.device_idx;
}

void CommBackendLCI::issueAm(int rank, const void *local_buf, size_t size, mr_t mr,
                              CompHandler localComp, AmHandler remoteComp, void *user_context) {
  submit(PendingOp{PendingOp::AM, rank, getThreadLocalDeviceIndex(), local_buf,
                   size, mr, localComp, remoteComp, user_context, 0,
                   lci::rmr_t()});
}

// One attempt to hand an operation to LCI. `done`: it completed in the call
// and the caller owes op.localComp. `retry`: LCI did not take it. `locked`:
// nor did it, because another thread was posting on the device. `capped`: an
// AM above m_maxEager, with m_rdvMax of them in flight. A refused operation
// keeps op.args for its next attempt.
CommBackendLCI::PostResult CommBackendLCI::postOp(PendingOp &op) {
  bool rdv = op.kind == PendingOp::AM && op.size > m_maxEager;
  if (rdv && detail::g_rdv_inflight.fetch_add(1, std::memory_order_relaxed) >=
                 m_rdvMax) {
    detail::g_rdv_inflight.fetch_sub(1, std::memory_order_relaxed);
    return PostResult::capped;
  }
  if (rdv) detail::rdvInflightAdd(op.rank);
  if (op.args == nullptr)
    op.args =
        new localCallbackArgs{op.localComp, op.user_context, rdv, op.rank};
  localCallbackArgs *args = op.args;
  void *buf = const_cast<void *>(op.local_buf);
  lci::status_t status;
  // LCI registers the buffer of a get or put that has no registration and is
  // too large to copy into a packet
  MRCallScope scope(mrCallsFor(op.dev, op.kind != PendingOp::AM &&
                                           op.mr == MR_NULL &&
                                           op.size > m_maxEager));
  static const char *const kKind[] = {"an active message", "a get", "a put"};
  lci::mr_t mr =
      transferMR(op.mr, op.dev, kKind[op.kind], op.kind == PendingOp::AM);
  try {
  switch (op.kind) {
  case PendingOp::AM:
    // the LCI tag carries remoteComp
    status = lci::post_am_x(op.rank, buf, op.size, m_local_comp, m_rcomp)
                 .mr(mr)
                 .device(m_devices[op.dev])
                 .tag(op.remoteComp)
                 .user_context(args)();
    break;
  case PendingOp::GET:
    status = lci::post_get_x(op.rank, buf, op.size, m_local_comp,
                             op.remote_disp, op.rmr)
                 .mr(mr)
                 .device(m_devices[op.dev])
                 .user_context(args)();
    break;
  case PendingOp::PUT:
    // network: completes once the data is delivered, never in this call
    // (no inject); see doc/internals/comm-backend.md, "Completion of a put"
    status = lci::post_put_x(op.rank, buf, op.size, m_local_comp,
                             op.remote_disp, op.rmr)
                 .mr(mr)
                 .device(m_devices[op.dev])
                 .comp_semantic(lci::comp_semantic_t::network)
                 .user_context(args)();
    break;
  }
  } catch (const std::runtime_error &e) {
    abortPostFailed(kKind[op.kind], buf, op.size, op.rank, e,
                    op.kind != PendingOp::AM);
  }
  if (op.kind == PendingOp::PUT && status.is_done())
    CmiAbort("LCI backend: a put of %zu bytes to process %d completed in its "
             "post call, so the message sent from its completion could reach "
             "the target before the data (doc/internals/comm-backend.md, "
             "\"Completion of a put\")\n", op.size, op.rank);
  if (status.is_posted()) return PostResult::posted;  // the callback frees args
  if (rdv) detail::rdvInflightSub(op.rank);
  if (!status.is_retry()) {
    delete args;
    op.args = nullptr;
    return PostResult::done;
  }
  return status.get_error().errorcode == lci::errorcode_t::retry_lock
             ? PostResult::locked
             : PostResult::retry;
}

// Hands the operation to LCI, or queues it: at once if its rank has a queue
// (then polling up to m_postTries times while it has), else after m_postTries
// attempts (one inside a completion callback) with progress in between. An
// attempt that only lost the device's post lock to another thread is repeated
// up to kLockTries times without counting. Never waits for LCI to take the
// operation.
void CommBackendLCI::submit(PendingOp op) {
  const int kLockTries = 1000;
  bool mayProgress = !detail::g_in_progress_callback;
  // An AM above m_maxEager polls only between attempts; the others, after
  // every post.
  bool pollAlways = op.kind != PendingOp::AM || op.size <= m_maxEager;
  if (m_nPending.load(std::memory_order_relaxed) != 0 &&
      m_pendingOfRank[op.rank].load(std::memory_order_relaxed) != 0) {
    enqueue(op);
    // Give a destination that is receiving the chance to take what is queued
    // before the caller allocates its next message.
    if (mayProgress)
      for (int i = 0; i < m_postTries &&
                      m_pendingOfRank[op.rank].load(std::memory_order_relaxed) != 0;
           i++)
        progressForPost(op.dev);
    return;
  }
  int tries = 0, lockTries = 0;
  while (true) {
    PostResult r = postOp(op);
    if (mayProgress && (pollAlways || r == PostResult::retry ||
                        r == PostResult::locked))
      progressForPost(op.dev);
    if (r == PostResult::posted) return;
    if (r == PostResult::done) {
      op.localComp({op.local_buf, op.size, op.user_context});
      return;
    }
    if (r == PostResult::capped || !mayProgress) break;
    if (r == PostResult::locked ? ++lockTries >= kLockTries
                                : ++tries >= m_postTries)
      break;
  }
  enqueue(op);
}

void CommBackendLCI::enqueue(const PendingOp &op) {
  std::lock_guard<std::mutex> lock(m_pendingMutex);
  if (!m_pending[op.rank]) m_pending[op.rank].reset(new std::deque<PendingOp>);
  std::deque<PendingOp> &q = *m_pending[op.rank];
  if (q.empty()) m_pendingRanks.push_back(op.rank);
  q.push_back(op);
  m_pendingOfRank[op.rank].fetch_add(1, std::memory_order_relaxed);
  m_pendingBytes.fetch_add(op.size, std::memory_order_relaxed);
  size_t n = m_nPending.fetch_add(1, std::memory_order_relaxed) + 1;
  m_everQueued++;
  m_everQueuedBytes += op.size;
  if (n > m_maxQueued) m_maxQueued = n;
}

// Posts queued operations, each rank's oldest first, until LCI refuses; the
// pass ends after kFailedRanks ranks were refused, and the next one starts
// with the ranks this one did not reach. One thread at a time (try-lock), and
// an operation leaves its queue under the lock once posted, so it is posted
// once. Handlers of operations that completed in the post run after the lock
// is released, since they may issue operations.
void CommBackendLCI::postPending() {
  const int kFailedRanks = 4;
  std::unique_lock<std::mutex> lock(m_pendingMutex, std::try_to_lock);
  if (!lock.owns_lock()) return;  // being posted, or appended to
  detail::g_in_post_pending = true;
  if (m_sendStats) {
    double now = CmiWallTimer();
    if (now - m_lastReport > 10.0) {
      reportQueues("periodic");
      m_lastReport = now;
    }
  }
  std::vector<PendingOp> completed;
  int failed = 0;
  for (size_t n = m_pendingRanks.size(); n > 0 && failed < kFailedRanks; n--) {
    int rank = m_pendingRanks.front();
    m_pendingRanks.pop_front();
    std::deque<PendingOp> &q = *m_pending[rank];
    while (!q.empty()) {
      PostResult r = postOp(q.front());
      if (r != PostResult::posted && r != PostResult::done) break;
      if (r == PostResult::done) completed.push_back(q.front());
      m_pendingBytes.fetch_sub(q.front().size, std::memory_order_relaxed);
      q.pop_front();
      m_pendingOfRank[rank].fetch_sub(1, std::memory_order_relaxed);
      m_nPending.fetch_sub(1, std::memory_order_release);
    }
    if (!q.empty()) {
      m_pendingRanks.push_back(rank);
      failed++;
    }
  }
  lock.unlock();
  for (const PendingOp &op : completed)
    op.localComp({op.local_buf, op.size, op.user_context});
  detail::g_in_post_pending = false;
}

void CommBackendLCI::reportQueues(const char *when) {
  std::string ranks;
  int listed = 0;
  for (int rank : m_pendingRanks) {
    if (listed++ == 16) {
      ranks += " ...";
      break;
    }
    ranks += " " + std::to_string(rank) + "(" +
             std::to_string(m_pending[rank]->size()) + ")";
  }
  std::string rdvRanks;
  listed = 0;
  for (int rank = 0; rank < lci::get_rank_n(); rank++) {
    uint32_t n = detail::g_rdv_of_rank[rank].load(std::memory_order_relaxed);
    if (n == 0) continue;
    if (listed++ == 16) {
      rdvRanks += " ...";
      break;
    }
    rdvRanks += " " + std::to_string(rank) + "(" + std::to_string(n) + ")";
  }
  CmiError("Reconverse> LCI sends, process %d, %s: %zu operations (%zu bytes) "
           "queued now, for %zu destination processes [process(operations):%s]; "
           "since start %zu operations (%zu bytes) waited in a queue, at most "
           "%zu at a time; %ld rendezvous sends in flight (limit %ld) "
           "[process(sends):%s]\n",
           lci::get_rank_me(), when,
           m_nPending.load(std::memory_order_relaxed),
           m_pendingBytes.load(std::memory_order_relaxed),
           m_pendingRanks.size(), ranks.c_str(), m_everQueued,
           m_everQueuedBytes, m_maxQueued,
           detail::g_rdv_inflight.load(std::memory_order_relaxed), m_rdvMax,
           rdvRanks.c_str());
}

// Prints the queue line if SIGUSR2 asked for it.
void CommBackendLCI::reportIfRequested() {
  if (g_report_requested.load(std::memory_order_relaxed) &&
      g_report_requested.exchange(false)) {
    std::lock_guard<std::mutex> lock(m_pendingMutex);
    reportQueues("on SIGUSR2");
  }
}

// Polls every device and posts from the queues until no operation is queued
// and no rendezvous send is in flight. Each time kFlushStallSeconds pass with
// neither count changing (a destination that does not poll) it reports the
// queues, and then returns if mayGiveUp; what is queued stays queued.
void CommBackendLCI::flushSends(bool mayGiveUp) {
  const double kFlushStallSeconds = 60.0;
  auto outstanding = [this](size_t &queued, long &inflight) {
    queued = m_nPending.load(std::memory_order_acquire);
    inflight = detail::g_rdv_inflight.load(std::memory_order_acquire);
    return queued != 0 || inflight > 0;
  };
  size_t lastQueued, queued;
  long lastInflight, inflight;
  if (!outstanding(lastQueued, lastInflight)) return;
  double lastChange = CmiWallTimer();
  for (unsigned long iter = 1; outstanding(queued, inflight); iter++) {
    for (int i = 0; i < (int)m_devices.size(); i++)
      progressDevice(i);
    if (queued != 0) postPending();
    reportIfRequested();
    if (queued != lastQueued || inflight != lastInflight) {
      lastQueued = queued;
      lastInflight = inflight;
      lastChange = CmiWallTimer();
    } else if (iter % 1024 == 0 &&
               CmiWallTimer() - lastChange > kFlushStallSeconds) {
      std::lock_guard<std::mutex> lock(m_pendingMutex);
      if (mayGiveUp) {
        reportQueues("flush gave up after 60 s without progress");
        return;
      }
      reportQueues("flush still waiting after 60 s without progress");
      lastChange = CmiWallTimer();
    }
  }
}

// What getRMR hands out for a registered buffer: the remote memory region on
// ONE device, and that device's index. A one-sided operation has to use the
// same device index on both ends (LCI creates devices collectively, so device
// i of each rank is connected to device i of every other), so the buffer's
// owner names the device and the initiator posts on it, whichever device the
// initiator's own thread uses. Handing out every device's region instead made
// the size grow with +lci_ndevices and outgrow CMK_NOCOPY_DIRECT_BYTES at two
// devices (#203).
struct WireRMR {
  uint32_t device_idx;
  uint32_t reserved;
  lci::rmr_t rmr;
};

static WireRMR readWireRMR(const void *rmr) {
  WireRMR w{};
  if (rmr != nullptr)
    std::memcpy(&w, rmr, sizeof(w));
  return w;
}

void CommBackendLCI::issueRget(int rank, const void *local_buf, size_t size,
                                mr_t local_mr, void* remote_buf, void *rmr,
                                CompHandler localComp, void *user_context) {
  WireRMR remote = readWireRMR(rmr);
  int dev = checkedDeviceIndex(remote.device_idx);
  transferMR(local_mr, dev, "a get's destination", false); // requesting PE
  uintptr_t remote_disp = (uintptr_t)remote_buf - remote.rmr.base;
  submit(PendingOp{PendingOp::GET, rank, dev, local_buf, size, local_mr,
                   localComp, 0, user_context, remote_disp, remote.rmr});
}

void CommBackendLCI::issueRput(int rank, const void *local_buf, size_t size,
                                mr_t local_mr, uintptr_t remote_disp, void *rmr,
                                CompHandler localComp, void *user_context) {
  WireRMR remote = readWireRMR(rmr);
  int dev = checkedDeviceIndex(remote.device_idx);
  transferMR(local_mr, dev, "a put's source", false); // requesting PE
  submit(PendingOp{PendingOp::PUT, rank, dev, local_buf, size, local_mr,
                   localComp, 0, user_context, remote_disp, remote.rmr});
}

// One rcomp per local rank. LCI numbers rcomps in the order a process
// registers them, so every process registering the same kinds in the same
// order (and every process has the same number of ranks) gives each (kind,
// rank) the same rcomp everywhere, and an initiator names the target's from
// its own table.
int CommBackendLCI::registerPutSignalKind(PutSignalHandler handler, void *ctx,
                                          int nranks) {
  int kind = m_num_put_signal_kinds.load(std::memory_order_relaxed);
  if (kind >= kMaxPutSignalKinds)
    CmiAbort("LCI backend: more than %d kinds of put signal\n",
             kMaxPutSignalKinds);
  uint64_t max_rcomp = lci::get_g_runtime().get_attr_max_imm_rcomp();
  auto entry = new PutSignalKind;
  for (int r = 0; r < nranks; r++) {
    lci::comp_t comp(new PutSignalComp(handler, ctx, r, &m_allocator));
    lci::rcomp_t rcomp = lci::register_rcomp(comp);
    if ((uint64_t)rcomp > max_rcomp)
      CmiAbort("LCI backend: put-signal kind %d needs remote completion %u for "
               "rank %d, but LCI's immediate data holds remote completions up "
               "to %llu: %d kinds of put signal with %d ranks per process are "
               "too many\n",
               kind, (unsigned)rcomp, r, (unsigned long long)max_rcomp,
               kind + 1, nranks);
    entry->comps.push_back(comp);
    entry->rcomps.push_back(rcomp);
  }
  m_put_signal_kinds[kind].store(entry, std::memory_order_release);
  m_num_put_signal_kinds.store(kind + 1, std::memory_order_release);
  return kind;
}

// issueRput with the signal as the tag of an LCI remote completion: the target
// gets a write with immediate data (ibv IBV_WR_RDMA_WRITE_WITH_IMM, ofi
// fi_writedata), whose target completion is raised after the data is placed.
// Its local completion means only that the source may be reused: LCI's write
// with immediate data asks for FI_DELIVERY_COMPLETE up to f54e1d8 and not
// since LCI #247, and nothing here relies on more than source reuse.
// Where the provider has none (cxi without FI_CXI_ENABLE_WRITEDATA), LCI
// posts a plain write and, once it completes, a zero-length message with the
// same immediate data. That write asks for FI_DELIVERY_COMPLETE, which cxi
// honours (its completion follows a flushing read at the target, so the data
// is visible), and that is what orders the message behind the data. But a
// write small enough to inject (64 bytes, LCI's default inject limit) has no
// completion to wait for, and LCI sends its message right away
// (post_putImms_fallback); cxi does not order a send after a write
// (FI_ORDER_SAW is not among its orderings), so the signal could arrive
// first. Asking for network completion keeps LCI from injecting there.
void CommBackendLCI::issueRputSignal(int rank, const void *local_buf,
                                     size_t size, mr_t local_mr,
                                     uintptr_t remote_disp, void *rmr,
                                     int dest_rank, int kind, uint16_t signal,
                                     CompHandler localComp,
                                     void *user_context) {
  if (!m_put_signal_capable)
    CmiAbort("LCI backend: put with signal is off\n");
  if (kind < 0 || kind >= m_num_put_signal_kinds.load(std::memory_order_acquire))
    CmiAbort("LCI backend: put signal of kind %d, which is not registered\n",
             kind);
  PutSignalKind *entry = m_put_signal_kinds[kind].load(std::memory_order_acquire);
  if (dest_rank < 0 || dest_rank >= (int)entry->rcomps.size())
    CmiAbort("LCI backend: put signal to rank %d, but the kind has %zu ranks\n",
             dest_rank, entry->rcomps.size());
  lci::rcomp_t rcomp = entry->rcomps[dest_rank];
  lci::status_t status;
  WireRMR remote = readWireRMR(rmr);
  int dev = checkedDeviceIndex(remote.device_idx);
  // Same reentrancy guard as issueRput.
  bool allow_retry = !detail::g_in_progress_callback;
  // As in postOp; LCI may copy the signal's tag and rcomp with the data.
  DeviceMRCalls *mrCalls = mrCallsFor(
      dev, local_mr == MR_NULL &&
               size + sizeof(lci::tag_t) + sizeof(lci::rcomp_t) > m_maxEager);
  lci::mr_t mr =
      transferMR(local_mr, dev, "a put with signal's source", false);
  if (m_put_signal_emulate) {
    // A plain write, reported when the network has completed it (not merely
    // when the source is free, as a buffer-copied put is), then the message.
    auto args = new EmulatedSignalArgs{localComp, user_context, rank, dev,
                                       rcomp, signal};
    do {
      try {
        MRCallScope scope(mrCalls);
        status = lci::post_put_x(rank, const_cast<void *>(local_buf), size,
                                 m_emulated_signal_comp, remote_disp,
                                 remote.rmr)
                     .mr(mr)
                     .device(m_devices[dev])
                     .comp_semantic(lci::comp_semantic_t::network)
                     .user_context(args)
                     .allow_retry(allow_retry)();
      } catch (const std::runtime_error &e) {
        abortPostFailed("a put with signal", local_buf, size, rank, e, true);
      }
      if (allow_retry) progressForPost(dev);
    } while (status.is_retry());
    if (status.is_done()) {
      sendEmulatedSignal(rank, dev, rcomp, signal);
      localComp({local_buf, size, user_context});
      delete args;
    }
    return;
  }
  auto args = new localCallbackArgs{localComp, user_context};
  do {
    try {
      MRCallScope scope(mrCalls);
      status = lci::post_put_x(rank, const_cast<void *>(local_buf), size,
                               m_local_comp, remote_disp, remote.rmr)
                   .mr(mr)
                   .device(m_devices[dev])
                   .remote_comp(rcomp)
                   .tag(signal)
                   .comp_semantic(m_put_signal_native
                                      ? lci::comp_semantic_t::memory
                                      : lci::comp_semantic_t::network)
                   .user_context(args)
                   .allow_retry(allow_retry)();
    } catch (const std::runtime_error &e) {
      abortPostFailed("a put with signal", local_buf, size, rank, e, true);
    }
    if (allow_retry) progressForPost(dev);
  } while (status.is_retry());
  if (status.is_done()) {
    localComp({local_buf, size, user_context});
    delete args;
  }
}

// The message LCI sends for a put with signal when the provider has no write
// with immediate data (post_putImm_fallback, progress_write): no payload, the
// tag and rcomp in the immediate data, on the device of the write.
void CommBackendLCI::sendEmulatedSignal(int rank, int dev, lci::rcomp_t rcomp,
                                        uint16_t signal) {
  // COMP_NULL never spins: a send that cannot go now waits in LCI's backlog.
  lci::status_t status =
      lci::post_am_x(rank, nullptr, 0, lci::COMP_NULL, rcomp)
          .device(m_devices[dev])
          .tag(signal)();
  if (!status.is_done())
    CmiAbort("LCI backend: the message of an emulated put signal was not "
             "sent: %s\n", status.error.get_str());
}

bool CommBackendLCI::threadMustPoll() {
  return detail::g_thread_context.device_poller;
}

DeviceMRCalls *CommBackendLCI::mrCallsFor(int dev, bool registers) {
  return m_poll_yields_to_mr && registers ? &m_mr_calls[dev] : nullptr;
}

// Whether to leave dev unpolled because memory is being registered on it.
// OFI providers take the lock a CQ read holds to register or deregister memory
// (tcp: the domain's progress lock; cxi: the endpoint's), and on macOS a
// thread polling in a loop takes it back before a waiting registration wakes
// up (#346). A registration then waits for at most the CQ read each polling
// thread has already begun. Once the device has gone unpolled for
// kMRWaitLimitNs, a poll goes ahead and the wait starts over, so overlapping
// registrations still leave it polled about once per kMRWaitLimitNs.
bool CommBackendLCI::pollGivesWayToMR(int dev) {
  DeviceMRCalls &c = m_mr_calls[dev];
  if (c.count.load(std::memory_order_relaxed) == 0) return false;
  int64_t now = steadyNs();
  int64_t since = c.givingWaySince.load(std::memory_order_relaxed);
  if (since == 0 && c.givingWaySince.compare_exchange_strong(
                        since, now, std::memory_order_relaxed))
    since = now;
  if (now - since > kMRWaitLimitNs) {
    // Starting the wait over also limits a stale stamp, left by a poller that
    // stamped just after the count fell to 0, to one poll.
    c.givingWaySince.store(now, std::memory_order_relaxed);
    c.overLimit.fetch_add(1, std::memory_order_relaxed);
    return false;
  }
  c.skipped.fetch_add(1, std::memory_order_relaxed);
  return true;
}

bool CommBackendLCI::progressDevice(int dev_idx) {
  // Returns false without polling while a registration has the device
  if (m_poll_yields_to_mr && pollGivesWayToMR(dev_idx)) return false;
  // OFI fi_cq_read is not thread-safe. Use a per-device trylock so at most
  // one thread polls each device CQ at a time. Callers that lose the race
  // simply return without making progress — the winning thread covers them.
  bool expected = false;
  if (!m_progress_locks[dev_idx].v.compare_exchange_strong(
          expected, true, std::memory_order_acquire,
          std::memory_order_relaxed)) {
    return false;
  }
  bool prev_in_cb = detail::g_in_progress_callback;
  detail::g_in_progress_callback = true;
  auto ret = lci::progress_x().device(m_devices[dev_idx])();
  detail::g_in_progress_callback = prev_in_cb;
  m_progress_locks[dev_idx].v.store(false, std::memory_order_release);
  return ret.is_done();
}

bool CommBackendLCI::progress(void) {
  bool did_progress = false;
  if (!detail::g_thread_context.tls_device.is_empty()) {
    did_progress = progressDevice(detail::g_thread_context.device_idx);
  } else {
    for (int i = 0; i < (int)m_devices.size(); i++)
      if (progressDevice(i))
        did_progress = true;
  }
  if (m_nPending.load(std::memory_order_relaxed) != 0 &&
      !detail::g_in_progress_callback && !detail::g_in_post_pending)
    postPending();
  if (!detail::g_in_progress_callback && !detail::g_in_post_pending)
    reportIfRequested();
  return did_progress;
}

// A post retried on another thread's device would otherwise wait for that
// device's poller to drain it.
void CommBackendLCI::progressForPost(int dev_idx) {
  progress();
  if (dev_idx != detail::g_thread_context.device_idx &&
      !detail::g_thread_context.tls_device.is_empty())
    progressDevice(dev_idx);
}

void CommBackendLCI::barrier(void) {
  // nonblocking barrier
  lci::comp_t comp = lci::alloc_counter();
  lci::barrier_x().device(getThreadLocalDevice()).comp(comp)();
  while (lci::counter_get(comp) == 0) {
    progress();
  }
  lci::free_comp(&comp);
}

static void sumLongOp(const void *left, const void *right, void *dst,
                      size_t n) {
  const long *l = static_cast<const long *>(left);
  const long *r = static_cast<const long *>(right);
  long *d = static_cast<long *>(dst);
  for (size_t i = 0; i < n; i++)
    d[i] = l[i] + r[i];  // right and dst may be the same buffer
}

// Calls progress() until the allreduce completes, as barrier() does. Converse
// messages that arrive meanwhile are queued.
void CommBackendLCI::allreduceSumLong(long *inout, int n) {
  std::vector<long> in(inout, inout + n);
  lci::comp_t comp = lci::alloc_counter();
  lci::allreduce_x(in.data(), inout, (size_t)n, sizeof(long), sumLongOp)
      .device(getThreadLocalDevice())
      .comp(comp)();
  while (lci::counter_get(comp) == 0) {
    progress();
  }
  lci::free_comp(&comp);
}

#if RECONVERSE_LCI_RECONFIGURE
bool CommBackendLCI::canReconfigure(void) {
  for (auto &d : m_devices)
    if (!lci::supports_reconfigure_peers(d)) return false;
  return true;
}

// The current processes exchange their devices' addresses and meet at a
// barrier; those that stay then replace the peer set of every device and meet
// again under the new ranks. The second barrier is needed because a message
// from a process with the new ranks must not reach one that has the old ones.
void CommBackendLCI::reconfigure(
    const std::vector<int> &survivors, int newNodeId,
    const std::vector<std::vector<char>> &newcomers, QuietFn quiet) {
  const std::vector<char> addr = networkAddress();
  const size_t len = addr.size();
  std::vector<char> old(len * lci::get_rank_n());
  lci::allgather_x(addr.data(), old.data(), len)
      .device(getThreadLocalDevice())();
  std::vector<char> table;
  for (int r : survivors)
    table.insert(table.end(), old.begin() + r * len,
                 old.begin() + (r + 1) * len);
  for (const std::vector<char> &a : newcomers)
    table.insert(table.end(), a.begin(), a.end());
  // Nothing may be posted, in LCI or here, when the ranks change.
  auto drained = [&] {
    for (auto &d : m_devices)
      if (lci::test_drained_x().device(d)().is_retry()) return false;
    return true;
  };
  barrier();
  while (!drained() || m_nPending.load(std::memory_order_acquire) > 0)
    progress();
  if (newNodeId < 0) {
    m_left = true;
    return;
  }
  if (quiet != nullptr) quiet(table);
  setPeers(table, (int)(survivors.size() + newcomers.size()), newNodeId);
}

// The addresses of this process's devices, one after the other.
std::vector<char> CommBackendLCI::networkAddress(void) {
  std::vector<char> r;
  for (auto &d : m_devices) {
    const std::vector<char> a = lci::get_endpoint_address(d);
    r.insert(r.end(), a.begin(), a.end());
  }
  return r;
}

std::string CommBackendLCI::networkProvider(void) {
  return lci::get_default_net_context().get_attr_ofi_provider_name();
}

void CommBackendLCI::join(const std::vector<char> &table, int numNodes,
                          int nodeId) {
  setPeers(table, numNodes, nodeId);
}

// Makes this process rank nodeId of numNodes, whose networkAddress()es are in
// table, and meets the others at a barrier.
void CommBackendLCI::setPeers(const std::vector<char> &table, int numNodes,
                              int nodeId) {
  const size_t devices = m_devices.size();
  const size_t len = table.size() / numNodes / devices;
  for (size_t d = 0; d < devices; d++) {
    std::vector<std::vector<char>> addrs;
    for (int i = 0; i < numNodes; i++) {
      const auto at = table.begin() + (i * devices + d) * len;
      addrs.emplace_back(at, at + len);
    }
    if (!lci::reconfigure_peers(addrs, nodeId, m_devices[d]))
      CmiAbort("LCI backend: device %d cannot change its set of processes\n",
               (int)d);
  }
  resetRankTables();
  meetNewPeers();
}

// Makes this process rank me of n known to all others and waits until all have
// changed their peers. Each process first sends to every lower rank; a process
// answers the higher ranks when all of them have written. So every connection
// is there afterwards, and no two processes opened one to each other at the
// same time (doc/internals/rescale.md, "Connections"). A receiver that has not
// changed its peers yet may not know the sender's new rank, so the messages
// match by tag alone.
void CommBackendLCI::meetNewPeers() {
  const int me = lci::get_rank_me(), n = lci::get_rank_n();
  auto exchange = [&](int firstTo, int endTo, int receives, lci::tag_t tag) {
    lci::comp_t comp = lci::alloc_counter();
    int64_t signals = 0;
    auto post = [&](auto &&op) {
      lci::status_t s;
      while ((s = op()).is_retry()) progress();
      if (s.is_posted()) signals++;
    };
    for (int i = 0; i < receives; i++)
      post([&] {
        return lci::post_recv_x(me, nullptr, 0, tag, comp)
            .device(getThreadLocalDevice())
            .matching_policy(lci::matching_policy_t::tag_only)();
      });
    for (int to = firstTo; to < endTo; to++)
      post([&] {
        return lci::post_send_x(to, nullptr, 0, tag, comp)
            .device(getThreadLocalDevice())
            .matching_policy(lci::matching_policy_t::tag_only)();
      });
    while (lci::counter_get(comp) < signals) progress();
    lci::free_comp(&comp);
  };
  exchange(0, me, n - 1 - me, 60000);
  exchange(me + 1, n, me, 60001);
}
#endif  // RECONVERSE_LCI_RECONFIGURE

// Registers nothing yet: getDeviceMR registers on a device when a transfer
// first needs it, and getRMR does for the device it exports.
mr_t CommBackendLCI::registerMemory(void *addr, size_t size) {
  auto region = new LazyMR(addr, size, m_devices.size());
  {
    std::lock_guard<std::mutex> lock(m_liveMrsMutex);
    m_liveMrs.insert(region);
  }
  return region;
}

// The message pool's blocks. Any thread may send from a block, on its own
// device, so the block is registered on every device when it is allocated,
// not on the send path the first time a device sends from it.
mr_t CommBackendLCI::registerMemoryAllDevices(void *addr, size_t size) {
  mr_t mr = registerMemory(addr, size);
  for (int i = 0; i < (int)m_devices.size(); i++) {
    char why[kRegistrationErrorBytes];
    why[0] = '\0';
    if (getDeviceMR(mr, i, why, sizeof(why)).is_empty())
      CmiAbort("LCI backend: the network refused to register a message pool "
               "block of %zu bytes at %p on network device %d: %s\n", size,
               addr, i, why);
  }
  return mr;
}

// Whether mr is a buffer that a transfer needs registered (not MR_NULL, not
// 0 bytes).
static bool needsRegistration(mr_t mr) {
  return mr != MR_NULL && static_cast<LazyMR *>(mr)->size > 0;
}

// Whether mr's buffer has a registration on dev, or needs none.
bool CommBackendLCI::registeredOn(mr_t mr, int dev, char *why,
                                  size_t whyBytes) {
  return !needsRegistration(mr) ||
         !getDeviceMR(mr, dev, why, whyBytes).is_empty();
}

bool CommBackendLCI::ensureRegisteredFor(mr_t mr, const void *rkey,
                                         char *why, size_t whyBytes) {
  WireRMR remote = readWireRMR(const_cast<void *>(rkey));
  return registeredOn(mr, checkedDeviceIndex(remote.device_idx), why,
                      whyBytes);
}

// The abort of a transfer of a buffer whose registration on device dev LCI
// refused (doc/internals/persistent-family.md, "A registration the NIC
// refuses"): a message's buffer is the runtime's host memory, and a get's or
// put's is a zero-copy buffer, which +nordma carries in messages instead.
[[noreturn]] void CommBackendLCI::abortRefused(mr_t mr, int dev,
                                               const char *what, bool message,
                                               const char *why) {
  auto region = static_cast<LazyMR *>(mr);
  if (message)
    CmiAbort("LCI backend: %s: the network refused to register message "
             "memory (host) at %p (%zu bytes) on network device %d: %s\n",
             what, region->addr, region->size, dev, why);
  CmiAbort("LCI backend: %s: the network refused to register %p (%zu bytes) "
           "on network device %d: %s. A zero-copy buffer has no path through "
           "host memory here [combo P52]; run with +nordma, which carries "
           "zero-copy transfers in messages\n",
           what, region->addr, region->size, dev, why);
}

lci::mr_t CommBackendLCI::transferMR(mr_t mr, int dev, const char *what,
                                     bool message) {
  lci::mr_t m = getDeviceMR(mr, dev);
  if (m.is_empty() && needsRegistration(mr)) {
    char why[kRegistrationErrorBytes];
    why[0] = '\0';
    m = getDeviceMR(mr, dev, why, sizeof(why)); // again, for LCI's message
    if (m.is_empty()) abortRefused(mr, dev, what, message, why);
  }
  return m;
}

// The owner's own device, so one-sided traffic spreads over the devices the
// way the buffers' owners do. A thread that is not a PE uses device 0.
static int exportDevice() {
  int dev = detail::g_thread_context.device_idx;
  return dev < 0 ? 0 : dev;
}

bool CommBackendLCI::tryGetRMR(mr_t mr, const void *base, void *addr,
                               size_t size, char *why, size_t whyBytes) {
  if (addr && size >= sizeof(WireRMR)) {
    int dev = exportDevice();
    WireRMR w{};
    w.device_idx = dev;
    // A region of 0 bytes has no registration, and its rmr stays zero.
    lci::mr_t local = getDeviceMR(mr, dev, why, whyBytes);
    if (local.is_empty() && needsRegistration(mr)) return false;
    if (!local.is_empty()) {
      w.rmr = lci::get_rmr(local);
      // Remote addresses are rmr.base plus the displacement; mr_base, the
      // registration's start, stays (ofi computes base - mr_base).
      auto *region = static_cast<LazyMR *>(mr);
      uintptr_t b = (uintptr_t)base, start = (uintptr_t)region->addr;
      if (b < start || b - start > region->size)
        CmiAbort("getRMR: base %p is outside the region [%p, +%zu)\n", base,
                 region->addr, region->size);
      w.rmr.base = b;
    }
    std::memcpy(addr, &w, sizeof(w));
  }
  return true;
}

size_t CommBackendLCI::getRMR(mr_t mr, const void *base, void *addr,
                              size_t size) {
  char why[kRegistrationErrorBytes];
  why[0] = '\0';
  if (!tryGetRMR(mr, base, addr, size, why, sizeof(why)))
    abortRefused(mr, exportDevice(),
                 "a buffer exported for one-sided transfers (CmiSetRdmaBufferInfo, a "
                 "persistent channel)", false, why);
  return sizeof(WireRMR);
}

void CommBackendLCI::deregisterMemory(mr_t mr) {
  {
    std::lock_guard<std::mutex> lock(m_liveMrsMutex);
    m_liveMrs.erase(mr);
  }
  releaseRegion(mr);
}

// Deregisters the devices a region was registered on, and frees it.
void CommBackendLCI::releaseRegion(mr_t mr) {
  auto region = static_cast<LazyMR *>(mr);
  for (int i = 0; i < (int)m_devices.size(); i++) {
    lci::mr_impl_t *impl = region->slots[i].load(std::memory_order_acquire);
    if (impl != nullptr) {
      lci::mr_t m(impl);
      MRCallScope scope(mrCallsFor(i));
      lci::deregister_memory(&m);
    }
  }
  delete region;
}

// Release any memory regions the application never handed back, e.g. buffers
// registered with CK_BUFFER_NODEREG. Must run while the devices are still alive
// (releaseRegion walks m_devices), so exit() calls this before free_device.
void CommBackendLCI::deregisterAllMemory() {
  std::unordered_set<void *> leftovers;
  {
    std::lock_guard<std::mutex> lock(m_liveMrsMutex);
    leftovers.swap(m_liveMrs);
  }
  for (void *mr : leftovers)
    releaseRegion(mr);
}

lci::device_t CommBackendLCI::getThreadLocalDevice() {
  if (detail::g_thread_context.tls_device.is_empty()) {
    CmiAssert(m_devices.size() > 0);
    return m_devices[0];
  } else {
    return detail::g_thread_context.tls_device;
  }
}

#if CMK_CUDA || CMK_HIP
namespace {
// Device memory is registered with the network while the buffer's GPU is the
// calling thread's current GPU. libfabric's cxi provider registers CUDA
// memory in the current context: a buffer on another GPU of the process
// fails with EIO (fi_mr_regattr "Input/output error", LCI's
// register_memory_impl), although LCI names the buffer's device in
// mr_attr.device.cuda. Seen on Delta's A40 nodes, job 25414881, for a get
// into the other GPU. Host memory, managed memory and memory on the current
// GPU leave the current device alone. The previous device is made current
// again at the end of the scope.
//
// Every registration passes through here, host memory included, so the
// pointer is classified with the CUDA driver call cuPointerGetAttributes,
// as LCI's own get_buffer_attr does: it reads the memory type and device
// ordinal without creating a context, where cudaPointerGetAttributes
// initializes the CUDA runtime and can create a primary context on device 0
// in a process that never used CUDA. For memory the driver does not know,
// the call succeeds and leaves the memory type 0; before cuInit (LCI's CUDA
// accelerator calls it at startup) it fails with CUDA_ERROR_NOT_INITIALIZED,
// and no device memory can exist then. The runtime calls cudaGetDevice and
// cudaSetDevice run only for device memory, whose owner already uses CUDA.
//
// HIP has no call below the runtime for this: hipPointerGetAttributes and
// the driver-style hipDrvPointerGetAttributes both initialize the HIP
// runtime, which sets up every device at once rather than a context per
// device on first use. LCI's HIP accelerator already calls hipInit at
// startup and hipPointerGetAttributes for every registration, so the call
// here initializes nothing new.
class BufferDeviceScope {
  int prev_ = -1;

public:
  explicit BufferDeviceScope(const void *p) {
    int cur = -1;
#if CMK_CUDA
    CUmemorytype type = (CUmemorytype)0;
    unsigned int managed = 0;
    int dev = -1;
    CUpointer_attribute attrs[3] = {CU_POINTER_ATTRIBUTE_MEMORY_TYPE,
                                    CU_POINTER_ATTRIBUTE_IS_MANAGED,
                                    CU_POINTER_ATTRIBUTE_DEVICE_ORDINAL};
    void *data[3] = {&type, &managed, &dev};
    if (cuPointerGetAttributes(3, attrs, data, (CUdeviceptr)p) !=
        CUDA_SUCCESS)
      return;
    if (type != CU_MEMORYTYPE_DEVICE || managed || dev < 0) return;
    if (cudaGetDevice(&cur) != cudaSuccess) {
      (void)cudaGetLastError();
      return;
    }
    if (cur == dev) return;
    if (cudaSetDevice(dev) != cudaSuccess) {
      (void)cudaGetLastError();
      return;
    }
#else
    // ROCm 6 names the fields type and device (ROCm 5's memoryType is gone);
    // conv-region-device-native.cpp reads the same two.
    hipPointerAttribute_t a;
    if (hipPointerGetAttributes(&a, p) != hipSuccess) {
      (void)hipGetLastError();
      return;
    }
    if (a.type != hipMemoryTypeDevice) return;
    if (hipGetDevice(&cur) != hipSuccess) {
      (void)hipGetLastError();
      return;
    }
    if (cur == a.device) return;
    if (hipSetDevice(a.device) != hipSuccess) {
      (void)hipGetLastError();
      return;
    }
#endif
    prev_ = cur;
  }
  ~BufferDeviceScope() {
    if (prev_ < 0) return;
#if CMK_CUDA
    (void)cudaSetDevice(prev_);
#else
    (void)hipSetDevice(prev_);
#endif
  }
  BufferDeviceScope(const BufferDeviceScope &) = delete;
  BufferDeviceScope &operator=(const BufferDeviceScope &) = delete;
};
} // namespace
#endif

// Registers the region on the device the first time it is asked for. Two
// threads can ask at once, e.g. the initiators of two gets from one buffer:
// both register, the first to publish wins, and the other releases its own.
// A region of 0 bytes is registered on no device and gets the empty mr_t:
// libfabric's efa provider refuses a registration of 0 bytes, and no transfer
// reaches the backend with 0 bytes (CmiIssueRget, CmiIssueRput).
// A registration LCI refuses (it throws std::runtime_error) returns the empty
// mr_t, with LCI's message in why if not null, and leaves the slot empty.
lci::mr_t CommBackendLCI::getDeviceMR(mr_t mr, int device_idx, char *why,
                                      size_t whyBytes) {
  if (mr == MR_NULL) {
    return lci::mr_t();
  }
  auto region = static_cast<LazyMR *>(mr);
  if (region->size == 0) {
    return lci::mr_t();
  }
  std::atomic<lci::mr_impl_t *> &slot = region->slots[device_idx];
  lci::mr_impl_t *impl = slot.load(std::memory_order_acquire);
  if (impl == nullptr) {
    MRCallScope scope(mrCallsFor(device_idx));
#if CMK_CUDA || CMK_HIP
    // the buffer's GPU is current while it is registered (see
    // BufferDeviceScope)
    BufferDeviceScope onBufferDevice(region->addr);
#endif
    lci::mr_impl_t *mine = nullptr;
    try {
      RegistrationRefuser refuses =
          g_testRefuser.load(std::memory_order_acquire);
      if (refuses != nullptr &&
          refuses(region->addr, region->size, device_idx))
        // as long as LCI's message, and with the cause at its end too
        throw std::runtime_error(std::string(300, '-') +
                                 " refused for a test "
                                 "(setTestRegistrationRefuser)");
      mine = lci::register_memory_x(region->addr, region->size)
                 .device(m_devices[device_idx])()
                 .get_impl();
    } catch (const std::runtime_error &e) {
      if (why != nullptr && whyBytes > 0) snprintf(why, whyBytes, "%s", e.what());
    }
    if (mine == nullptr) return lci::mr_t();
    if (slot.compare_exchange_strong(impl, mine, std::memory_order_acq_rel,
                                     std::memory_order_acquire)) {
      impl = mine;
    } else {
      lci::mr_t lost(mine);
      lci::deregister_memory(&lost);
    }
  }
  return lci::mr_t(impl);
}

// LCI registers on the fly, and deregisters after delivery, every rendezvous
// AM receive buffer it gets without a registration. With many large AMs in
// flight those registrations ran the NIC out of them: cxi fi_mr_regattr "No
// space left on device" at 2 processes x 64 PEs (uiuc-hpc/lci#225). CmiAlloc
// takes the buffer from the polling thread's message pool, whose blocks
// alloc_mempool_block registered on every device, so LCI gets that instead.
#if RECONVERSE_LCI_ALLOCATE_WITH_MR
void *AllocatorLCI::allocate_with_mr(size_t size, lci::device_t device,
                                     lci::mr_t *mr) {
  void *msg = CmiAlloc(size);
  *mr = g_lci_backend ? g_lci_backend->getMRForDevice(MRFIELD(msg), device)
                      : lci::mr_t();
  return msg;
}
#endif

// A buffer from outside the pool (BIG_MSG and up) is registered here on that
// one device, and deregistered when it is freed. Empty, so LCI registers the
// buffer itself, for a buffer with no region, a device that is not ours, or
// once exit() has released the regions: free_device still drains completions,
// and the pool blocks' handles are stale by then.
lci::mr_t CommBackendLCI::getMRForDevice(mr_t mr, lci::device_t device) {
  if (mr == MR_NULL || g_pool_mrs_released)
    return lci::mr_t();
  for (int i = 0; i < (int)m_devices.size(); i++)
    if (m_devices[i] == device)
      return getDeviceMR(mr, i);
  return lci::mr_t();
}

// The device a remote buffer's owner named. Every process must run with the
// same +lci_ndevices; checked in every build, since an index past the end
// would post on a device that does not exist.
int CommBackendLCI::checkedDeviceIndex(uint32_t device_idx) {
  if (device_idx >= m_devices.size())
    CmiAbort("LCI backend: a remote buffer is registered on device %u, but "
             "this process has %zu devices; run every process with the same "
             "+lci_ndevices\n", device_idx, m_devices.size());
  return (int)device_idx;
}

} // namespace lci_impl
} // namespace comm_backend
