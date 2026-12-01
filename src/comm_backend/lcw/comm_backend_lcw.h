#ifndef RECONVERSE_COMM_BACKEND_LCW_H
#define RECONVERSE_COMM_BACKEND_LCW_H

#include "lcw.hpp"

// Set when LCW has its MPI backend and reconverse's build found MPI too, so
// the backend can take a communicator from the program (MPI interop).
#if defined(LCW_ENABLE_BACKEND_MPI) && defined(RECONVERSE_LCW_FOUND_MPI)
#define RECONVERSE_LCW_MPI 1
#endif

namespace comm_backend {
namespace lcw_impl {
struct AllocatorLCW : lcw::allocator_base_t {
  void *allocate(size_t size) override { return CmiAlloc(size); }

  void deallocate(void *ptr) override { CmiFree(ptr); }
};

struct device_t {
  lcw::device_t device;
  std::atomic<lcw::tag_t> next_rdv_tag;
  lcw::tag_t max_rdv_tag;
  device_t() : device(nullptr), next_rdv_tag(0), max_rdv_tag(0) {}
  bool is_empty() const { return device == nullptr; }
  lcw::tag_t getNextRdvTag() {
    return next_rdv_tag.fetch_add(1, std::memory_order_relaxed) % max_rdv_tag;
  }
};

// The LCW backend that a +lcw_backend value names (nullptr: none given, the
// default, mpi), with auto resolved as lcw::initialize resolves it. False
// for a name that is not one of auto, mpi, lci, lci2, lci1, gex.
bool resolveBackend(const char *name, lcw::backend_t *backend);

class CommBackendLCW : public CommBackendBase {
public:
  void init(char **argv) override;
  void init_mempool() override {}
  void exit() override;
  void abortAll(int exit_code, const char *msg) override;
  void checkThreads(int num_threads) override;
  void initThread(int thread_id, int num_threads) override;
  void exitThread() override;
  int getMyNodeId() override;
  int getNumNodes() override;
  AmHandler registerAmHandler(CompHandler handler) override;
  void issueAm(int rank, const void *local_buf, size_t size, mr_t mr,
               CompHandler localComp, AmHandler remoteComp,
               void *user_context) override;
  bool progress(void) override;
  void barrier(void) override;
  size_t getMaxEagerBytes() override { return eager_threshold; }

private:
  struct threadContext {
    int thread_id;
    device_t device;
  };

  std::vector<device_t> m_devices;
  lcw::comp_t m_local_comp;
  lcw::comp_t m_remote_comp;
  AllocatorLCW m_allocator;

  size_t eager_threshold;

  // LCW runs on its MPI backend
  bool m_mpi = false;
  // ... on a communicator the program gave (CmiInteropSetMpiComm); the
  // program owns MPI, and m_mpi_provided is the thread level it has
  bool m_mpi_interop = false;
  int m_mpi_provided = 0;

  device_t *getThreadLocalDevice();

  friend void remoteRdvHeaderCallback(lcw::request_t request);
};

} // namespace lcw_impl
} // namespace comm_backend

#endif // RECONVERSE_COMM_BACKEND_LCW_H
