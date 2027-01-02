#ifndef COMM_BACKEND_INTERNAL_H
#define COMM_BACKEND_INTERNAL_H

#include <atomic>
#include <cstdio>
#include <vector>
#include <cstring>

#include "mempool.h"
#include "comm_backend/comm_backend.h"
#include "converse_config.h"

namespace comm_backend {

class CommBackendBase {
public:
  virtual void init(char **argv) = 0;
  virtual void init_mempool() = 0;
  virtual void exit() = 0;
  virtual void abortAll(int exit_code, const char *msg) {}
  virtual void checkThreads(int num_threads) {}
  virtual void initThread(int thread_id, int num_threads) {}
  virtual void exitThread() {}
  virtual int getMyNodeId() = 0;
  virtual int getNumNodes() = 0;
  virtual bool isRMACapable() { return false; }
  virtual AmHandler registerAmHandler(CompHandler handler) = 0;
  virtual void issueAm(int rank, const void *local_buf, size_t size, mr_t mr,
                       CompHandler localComp, AmHandler remoteComp, void *user_context) = 0;
  virtual void issueRget(int rank, const void *local_buf, size_t size,
                         mr_t local_mr, void *remote_buf, void *rmr,
                         CompHandler localComp, void *user_context) {
    // Default implementation: not supported
    CmiAbort("Rget not supported in this backend");
  }
  virtual void issueRput(int rank, const void *local_buf, size_t size,
                         mr_t local_mr, uintptr_t remote_disp, void *rmr,
                         CompHandler localComp, void *user_context) {
    // Default implementation: not supported
    CmiAbort("Rput not supported in this backend");
  }
  // Put with signal: unsupported unless a backend overrides all four.
  virtual bool isPutSignalCapable() { return false; }
  virtual bool isPutSignalNative() { return false; }
  virtual size_t getMaxEagerBytes() { return 0; }
  virtual int registerPutSignalKind(PutSignalHandler handler, void *ctx,
                                    int nranks) {
    CmiAbort("Rput with a signal is not supported in this backend");
    return -1;
  }
  virtual void issueRputSignal(int rank, const void *local_buf, size_t size,
                               mr_t local_mr, uintptr_t remote_disp, void *rmr,
                               int dest_rank, int kind, uint16_t signal,
                               CompHandler localComp, void *user_context) {
    CmiAbort("Rput with a signal is not supported in this backend");
  }
  // return true if there is more work to do
  virtual bool progress(void) = 0;
  // True if this thread must poll progress whatever +backend_poll_thread says,
  // because no other thread would progress something it depends on
  virtual bool threadMustPoll() { return false; }
  virtual void flushSends(bool mayGiveUp) {}
  virtual void barrier(void) = 0;
  virtual bool canAllreduce(void) { return false; }
  virtual void allreduceSumLong(long *inout, int n) {
    (void)inout;
    (void)n;
    CmiAbort("allreduceSumLong: this communication backend has no "
             "allreduce, which a rescale needs; use the LCI backend");
  }
  virtual bool canReconfigure(void) { return false; }
  virtual void reconfigure(const std::vector<int> &survivors, int newNodeId,
                           const std::vector<std::vector<char>> &newcomers,
                           QuietFn quiet) {
    (void)survivors;
    (void)newNodeId;
    (void)newcomers;
    (void)quiet;
    CmiAbort("reconfigure: this communication backend cannot change the set "
             "of processes");
  }
  virtual std::vector<char> networkAddress(void) { return {}; }
  virtual std::string networkProvider(void) { return ""; }
  virtual void join(const std::vector<char> &table, int numNodes, int nodeId) {
    (void)table;
    (void)numNodes;
    (void)nodeId;
    CmiAbort("join: this communication backend cannot change the set of "
             "processes");
  }
  virtual mr_t registerMemory(void *addr, size_t size) { return MR_NULL; }
  virtual bool ensureRegisteredFor(mr_t mr, const void *rkey, char *why,
                                   size_t whyBytes) {
    return true;
  }
  virtual bool tryGetRMR(mr_t mr, const void *base, void *addr, size_t size,
                         char *why, size_t whyBytes) {
    getRMR(mr, base, addr, size);
    return true;
  }
  virtual size_t getRMR(mr_t mr, const void *base, void *addr, size_t size) {
    return 0;
  }
  virtual void deregisterMemory(mr_t mr) {}
  // As comm_backend::malloc; nullptr for the fallback allocator
  virtual void *malloc(int nbytes) { return nullptr; };
  virtual void free(void* msg) {};
  virtual ~CommBackendBase() {};
};

// Whether a run with these arguments sends through LCW's MPI backend. It
// reads +backend and +lcw_backend as init() and CommBackendLCW::init() do.
bool usesMpiTransport(char **argv);
// setTestRegistrationRefuser's function, or null
extern std::atomic<RegistrationRefuser> g_testRefuser;
// The communicator given to CmiInteropSetMpiComm, as a Fortran handle
extern bool gInteropMpiCommSet;
extern int gInteropMpiComm;

} // namespace comm_backend

#ifdef RECONVERSE_ENABLE_COMM_LCI2
#include "comm_backend/lci/comm_backend_lci.h"
#endif
#ifdef RECONVERSE_ENABLE_COMM_LCW
#include "comm_backend/lcw/comm_backend_lcw.h"
#endif

#endif // COMM_BACKEND_INTERNAL_H
