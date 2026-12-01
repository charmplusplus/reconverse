#include "converse_internal.h"
#ifdef RECONVERSE_LCW_MPI
#include "lcw_mpi.hpp"
#endif

namespace comm_backend {
namespace lcw_impl {

CommBackendLCW *g_lcw_backend = nullptr;

namespace detail {
struct ThreadContext {
  int thread_id;
  int device_idx;
  device_t *tls_device;
};

thread_local ThreadContext g_thread_context;

struct RdvHeaderMsg {
  lcw::tag_t rdv_tag;
  size_t size;
};
} // namespace detail

std::vector<CompHandler> g_handlers;

struct localCallbackArgs {
  CompHandler handler;
  void *user_context;
};

void localCallback(lcw::request_t request) {
  auto args = reinterpret_cast<localCallbackArgs *>(request.user_context);
  if (!args) {
    // This is a rdv header message, just free the buffer
    auto rndv_msg = reinterpret_cast<detail::RdvHeaderMsg *>(request.buffer);
    delete rndv_msg;
    return;
  }
  auto handler = args->handler;
  auto user_context = args->user_context;
  delete args;
  handler({request.buffer, static_cast<size_t>(request.length), user_context});
}

void remoteRdvHeaderCallback(lcw::request_t request);

void remoteCallback(lcw::request_t request) {
  size_t msg_length = static_cast<size_t>(request.length);
  if (msg_length == sizeof(detail::RdvHeaderMsg)) {
    // Here we exploit the fact that a normal reconverse message is always
    // larger than sizeof(RdvHeaderMsg).
    remoteRdvHeaderCallback(request);
    return;
  }
  auto am_handler = 0; // only one AM handler is supported
  auto handler = g_handlers[am_handler];
  handler({request.buffer, msg_length, nullptr});
}

void localRdvHeaderCallback(lcw::request_t request) {
  auto rndv_msg = reinterpret_cast<detail::RdvHeaderMsg *>(request.buffer);
  delete rndv_msg;
}

void remoteRdvHeaderCallback(lcw::request_t request) {
  auto header = reinterpret_cast<detail::RdvHeaderMsg *>(request.buffer);
  // post another receive to get the actual AM message
  void *buffer = CmiAlloc(header->size);
  while (!lcw::recv(g_lcw_backend->getThreadLocalDevice()->device, request.rank,
                    header->rdv_tag, buffer, header->size,
                    g_lcw_backend->m_remote_comp, nullptr)) {
    g_lcw_backend->progress();
  }
  CmiFree(request.buffer);
}

bool resolveBackend(const char *name, lcw::backend_t *backend) {
  if (name == nullptr || strcmp(name, "mpi") == 0) {
    *backend = lcw::backend_t::MPI;
  } else if (strcmp(name, "lci") == 0 || strcmp(name, "lci2") == 0) {
    *backend = lcw::backend_t::LCI2;
  } else if (strcmp(name, "lci1") == 0) {
    *backend = lcw::backend_t::LCI;
  } else if (strcmp(name, "gex") == 0) {
    *backend = lcw::backend_t::GEX;
  } else if (strcmp(name, "auto") == 0) {
    // As lcw::alloc_backend: MPI, LCI2, LCI in that order of preference,
    // unless LCW_BACKEND_AUTO names one (in LCW's names, where lci is LCI 1).
#ifdef LCW_ENABLE_BACKEND_MPI
    *backend = lcw::backend_t::MPI;
#elif defined(LCW_ENABLE_BACKEND_LCI2)
    *backend = lcw::backend_t::LCI2;
#else
    *backend = lcw::backend_t::LCI;
#endif
    const char *env = getenv("LCW_BACKEND_AUTO");
    if (env != nullptr) {
      if (strcmp(env, "mpi") == 0) *backend = lcw::backend_t::MPI;
      else if (strcmp(env, "lci") == 0) *backend = lcw::backend_t::LCI;
      else if (strcmp(env, "lci2") == 0) *backend = lcw::backend_t::LCI2;
      else if (strcmp(env, "gex") == 0) *backend = lcw::backend_t::GEX;
    }
  } else {
    return false;
  }
  return true;
}

#ifdef RECONVERSE_LCW_MPI
static const char *mpiThreadLevelName(int level) {
  if (level == MPI_THREAD_SINGLE) return "MPI_THREAD_SINGLE";
  if (level == MPI_THREAD_FUNNELED) return "MPI_THREAD_FUNNELED";
  if (level == MPI_THREAD_SERIALIZED) return "MPI_THREAD_SERIALIZED";
  if (level == MPI_THREAD_MULTIPLE) return "MPI_THREAD_MULTIPLE";
  return "an unknown level";
}

// Aborts unless MPI provides `required`. One PE per process: the only thread
// that calls MPI for the runtime is the one that called ConverseInit, and the
// runtime and LCW start no other. Several: every PE sends and polls from its
// own thread, without a lock.
// num_threads is 1 when init calls it, before the PE count is known, so that
// message also names the level several PEs need: a program that raised the
// level only to `required` would otherwise abort again in checkThreads.
static void requireThreadLevel(int provided, int required, int num_threads) {
  if (provided >= required) return;
  if (num_threads > 1)
    CmiAbort("MPI interop over LCW: this process has %d PEs, which needs "
             "%s, but MPI provides %s. Initialize MPI with "
             "MPI_Init_thread(..., %s, ...), or run one PE per process.\n",
             num_threads, mpiThreadLevelName(required),
             mpiThreadLevelName(provided), mpiThreadLevelName(required));
  CmiAbort("MPI interop over LCW: ConverseInit is called on a thread other "
           "than the one that initialized MPI, but MPI provides %s. That "
           "needs %s with one PE per process and MPI_THREAD_MULTIPLE with "
           "several. Initialize MPI with MPI_Init_thread at the level the "
           "run needs, or, with one PE per process, start the runtime on "
           "the thread that initialized MPI.\n",
           mpiThreadLevelName(provided), mpiThreadLevelName(required));
}
#endif

void CommBackendLCW::init(char **argv) {
  CmiAssertMsg(g_lcw_backend == nullptr,
               "LCW backend has already been initialized");
  g_lcw_backend = this;

  eager_threshold = 8192;
  CmiGetArgInt(argv, "+lcw_eager_threshold", (int *)&eager_threshold);
  char *backend_str = nullptr;
  CmiGetArgStringDesc(
      argv, "+lcw_backend", &backend_str,
      "LCW backend to use {auto, mpi, lci, lci2, lci1, gex}. Default=mpi");
  lcw::backend_t backend;
  if (!resolveBackend(backend_str, &backend))
    CmiAbort("Unknown +lcw_backend %s: expected auto, mpi, lci, lci2, lci1 "
             "or gex.\n", backend_str);
#ifdef RECONVERSE_LCW_MPI
  if (gInteropMpiCommSet) {
    // comm_backend::init has checked that the backend is MPI.
    int initialized = 0, finalized = 0;
    MPI_Initialized(&initialized);
    if (initialized) MPI_Finalized(&finalized);
    if (!initialized || finalized)
      CmiAbort("CmiInteropSetMpiComm: MPI must be initialized, and not yet "
               "finalized, when ConverseInit is called.\n");
    m_mpi = true;
    MPI_Comm comm = MPI_Comm_f2c(gInteropMpiComm);
    int inter = 0;
    MPI_Comm_test_inter(comm, &inter);
    if (inter)
      CmiAbort("CmiInteropSetMpiComm: the communicator is an "
               "intercommunicator; the runtime needs an intracommunicator, "
               "whose ranks are its processes.\n");
    // With one PE per process, the least this thread needs; checkThreads
    // raises it once the PE count is known.
    int is_main = 0;
    MPI_Is_thread_main(&is_main);
    MPI_Query_thread(&m_mpi_provided);
    requireThreadLevel(m_mpi_provided,
                       is_main ? MPI_THREAD_SINGLE : MPI_THREAD_SERIALIZED, 1);
    m_mpi_interop = true;
    // LCW's own level check is given the level MPI has, so it passes: LCW
    // cannot know the PE count, and the checks here and in checkThreads do.
    lcw::initialize_mpi(comm, m_mpi_provided);
  } else
#endif
  {
    lcw::initialize(backend);
    m_mpi = backend == lcw::backend_t::MPI;
  }

  m_local_comp = lcw::alloc_handler(localCallback);
  m_remote_comp = lcw::alloc_handler(remoteCallback);

  int num_devices = 1;
  CmiGetArgInt(argv, "+lcw_ndevices", (int *)&num_devices);
  CmiAssert(num_devices >= 1);
  m_devices = std::vector<device_t>(num_devices);
  for (int i = 0; i < num_devices; i++) {
    m_devices[i].device = lcw::alloc_device(eager_threshold, m_remote_comp);
    m_devices[i].max_rdv_tag = lcw::get_max_tag(m_devices[i].device);
  }

  lcw::set_custom_allocator(&m_allocator);
  barrier();
}

void CommBackendLCW::exit() {
  for (auto &device : m_devices) {
    lcw::free_device(device.device);
  }
  m_devices.clear();
  lcw::free_handler(m_local_comp);
  lcw::free_handler(m_remote_comp);
  lcw::finalize();

  g_lcw_backend = nullptr;
}

// With the MPI backend, ends every process of the job; LCW's other backends
// have no call for it.
void CommBackendLCW::abortAll(int exit_code, const char *msg) {
#ifdef RECONVERSE_LCW_MPI
  if (!m_mpi) return;
  int initialized = 0, finalized = 0;
  if (MPI_Initialized(&initialized) != MPI_SUCCESS || !initialized) return;
  if (MPI_Finalized(&finalized) != MPI_SUCCESS || finalized) return;
  MPI_Abort(MPI_COMM_WORLD, exit_code);
#endif
}

void CommBackendLCW::checkThreads(int num_threads) {
#ifdef RECONVERSE_LCW_MPI
  if (m_mpi_interop && num_threads > 1)
    requireThreadLevel(m_mpi_provided, MPI_THREAD_MULTIPLE, num_threads);
#endif
}

void CommBackendLCW::initThread(int thread_id, int num_threads) {
  detail::g_thread_context.thread_id = thread_id;
  int nthreads_per_device =
      (num_threads + m_devices.size() - 1) / m_devices.size();
  int device_id = thread_id / nthreads_per_device;
  CmiAssert(device_id < m_devices.size());
  detail::g_thread_context.device_idx = device_id;
  detail::g_thread_context.tls_device = &m_devices[device_id];
}

void CommBackendLCW::exitThread() {
  detail::g_thread_context.tls_device = nullptr;
  detail::g_thread_context.device_idx = -1;
  detail::g_thread_context.thread_id = -1;
}

int CommBackendLCW::getMyNodeId() { return lcw::get_rank_me(); }

int CommBackendLCW::getNumNodes() { return lcw::get_rank_n(); }

// One handler only: a message here names none, and remoteCallback calls the
// first. A later caller gets -1, as where there is no backend, and sends
// Converse messages instead (CmiSignal does).
AmHandler CommBackendLCW::registerAmHandler(CompHandler handler) {
  if (!g_handlers.empty()) return -1;
  g_handlers.push_back(handler);
  return 0;
}

void CommBackendLCW::issueAm(int rank, const void *local_buf, size_t size,
                             mr_t mr, CompHandler localComp,
                             AmHandler remoteComp, void *user_context) {
  CmiAssertMsg(remoteComp == 0, "Unexpected remote completion handler");
  if (size <= eager_threshold) {
    auto args = new localCallbackArgs{localComp, user_context};
    while (!lcw::put(getThreadLocalDevice()->device, rank,
                     const_cast<void *>(local_buf), size, m_local_comp, args)) {
      progress();
    }
  } else {
    // Rendezvous protocol
    lcw::tag_t rdv_tag = getThreadLocalDevice()->getNextRdvTag();
    // Send a small control message to the remote side to notify the incoming
    // large AM message.
    detail::RdvHeaderMsg *rndv_msg = new detail::RdvHeaderMsg{rdv_tag, size};
    while (!lcw::put(getThreadLocalDevice()->device, rank, rndv_msg,
                     sizeof(detail::RdvHeaderMsg), m_local_comp, nullptr)) {
      progress();
    }
    // Post a send for actual data
    auto args = new localCallbackArgs{localComp, user_context};
    while (!lcw::send(getThreadLocalDevice()->device, rank, rdv_tag,
                      const_cast<void *>(local_buf), size, m_local_comp,
                      args)) {
      progress();
    }
  }
}

bool CommBackendLCW::progress(void) {
  if (detail::g_thread_context.tls_device) {
    // If we are assigned a thread-local device, make progress on it.
    bool did_something =
        lcw::do_progress(detail::g_thread_context.tls_device->device);
    if (did_something)
      return true;
    else
      return false;
  } else {
    // We are not assigned a thread-local device.
    // We are the main thread. Make progress on all devices.
    bool did_progress = false;
    for (auto &device : m_devices) {
      auto did_something = lcw::do_progress(device.device);
      if (did_something)
        did_progress = true;
    }
    return did_progress;
  }
}

void CommBackendLCW::barrier(void) {
  // nonblocking barrier
  lcw::barrier(getThreadLocalDevice()->device);
}

device_t *CommBackendLCW::getThreadLocalDevice() {
  if (!detail::g_thread_context.tls_device) {
    CmiAssert(m_devices.size() > 0);
    return &m_devices[0];
  } else {
    return detail::g_thread_context.tls_device;
  }
}

} // namespace lcw_impl
} // namespace comm_backend
