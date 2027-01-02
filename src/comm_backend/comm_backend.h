#ifndef RECONVERSE_COMM_BACKEND_H
#define RECONVERSE_COMM_BACKEND_H

#include <string>
#include <vector>
#include <cstddef>
#include <cstdint>

#define MEMPOOL_INIT_SIZE_MB_DEFAULT   32
#define MEMPOOL_EXPAND_SIZE_MB_DEFAULT 64
#define MEMPOOL_MAX_SIZE_MB_DEFAULT    512
#define MEMPOOL_LB_DEFAULT             0
#define MEMPOOL_RB_DEFAULT             134217728

namespace comm_backend {

struct Status {
  const void *local_buf;
  size_t size;
  void *user_context;
};
using CompHandler = void (*)(Status status);
using AmHandler = int;
// Raised on the target of a put issued with issueRputSignal, once the data
// is in place. ctx is what registerPutSignalKind was given; dest_rank (the
// local rank of a PE of this process) and signal are what the initiator
// passed. src_rank is the initiating process, or -1 when the backend does not
// report it; size is the number of bytes written, or 0 when the backend does
// not report it. The LCI backend reports neither for a native write with
// immediate data (LCI's completion of a remote write carries the immediate
// data only), and only the source when LCI emulates the signal with a
// zero-length message, so a caller that needs the length must carry it with
// the data. The handler runs on whatever thread polls the backend, inside
// progress(), so it must not block or poll.
using PutSignalHandler = void (*)(void *ctx, int dest_rank, uint16_t signal,
                                  int src_rank, size_t size);
using mr_t = void *;
const mr_t MR_NULL = nullptr;

/**
 * @brief Initialize the communication backend. Not thread-safe.
 */
void init(char **argv);
/**
 * @brief Finalize the communication backend. Not thread-safe.
 */

void init_mempool();

void exit();
/**
 * @brief Ask the launcher to end every process of the job, as MPI_Abort does.
 * Called from CmiAbort before this process aborts; a no-op when the backend
 * has no process manager to ask (lcrun's file bootstrap, single process).
 */
void abortAll(int exit_code, const char *msg);
/**
 * @brief Check that the process can run num_threads PE threads over this
 * backend; aborts with a message if not. Called by ConverseInit on its own
 * thread once the per-process PE count is known, before any PE thread exists.
 */
void checkThreads(int num_threads);
/**
 * @brief Initialize the communication backend for a new thread. Not
 * thread-safe.
 */
void initThread(int thread_id, int num_threads);
/**
 * @brief Finalize the communication backend for a thread. Not thread-safe.
 */
void exitThread();
/**
 * @brief Get the node ID of the current process. Thread-safe.
 */
int getMyNodeId();
/**
 * @brief Get the number of nodes in the system. Thread-safe.
 */
int getNumNodes();
/**
 * @brief Check if the backend supports RMA operations. Thread-safe.
 */
bool isRMACapable();
/**
 * @brief Register an active message handler. Not thread-safe. Returns -1
 * where there is no backend, or where the backend takes no more handlers
 * (LCW takes one); the caller then uses Converse messages.
 */
AmHandler registerAmHandler(CompHandler handler);
/**
 * @brief Issue an active message. Thread-safe.
 */
void issueAm(int rank, const void *local_buf, size_t size, mr_t mr,
             CompHandler localComp, AmHandler remoteComp, void *user_context);
/**
 * @brief Issue a remote get operation. Thread-safe.
 */
void issueRget(int rank, const void *local_buf, size_t size, mr_t local_mr,
               void* remote_buf, void *rmr, CompHandler localComp, void *user_context);
/**
 * @brief Issue a remote put operation, to remote_disp bytes past the base
 * the owner gave getRMR. localComp runs once the data is in the target
 * buffer, so a message sent from it arrives after the data. Thread-safe.
 */
void issueRput(int rank, const void *local_buf, size_t size, mr_t local_mr,
               uintptr_t remote_disp, void *rmr, CompHandler localComp, void *user_context);
/**
 * @brief Whether issueRputSignal is supported. Thread-safe. When false, a
 * caller must announce a put's data some other way, e.g. a message sent
 * after the put's local completion.
 */
bool isPutSignalCapable();
/**
 * @brief Whether a put with signal is one network operation (a write with
 * immediate data), rather than the write followed, once it has completed,
 * by a message carrying the signal (LCI's emulation where the provider has
 * no write with immediate data, or +lci_put_signal_emulate). An emulated
 * one costs about a round trip more, so a small put may be cheaper as one
 * message with the data and the signal. False when !isPutSignalCapable().
 */
bool isPutSignalNative();
/**
 * @brief The largest message the backend sends eagerly, in one packet,
 * rather than by a rendezvous; 0 when it does not say. Thread-safe.
 */
size_t getMaxEagerBytes();
/**
 * @brief Add a kind of put signal, raising handler(ctx, ...) for puts of this
 * kind to any of the nranks local ranks of this process; returns the kind's
 * number, 0 for the first. Collective: every process adds the same kinds in
 * the same order, from one thread, before any peer can issue a put of the
 * new kind. Only when isPutSignalCapable().
 */
int registerPutSignalKind(PutSignalHandler handler, void *ctx, int nranks);
/**
 * @brief issueRput whose arrival raises the handler of `kind` on process
 * `rank`, with dest_rank and signal, after the data is visible in the target
 * buffer. localComp runs when local_buf may be reused. Thread-safe.
 */
void issueRputSignal(int rank, const void *local_buf, size_t size,
                     mr_t local_mr, uintptr_t remote_disp, void *rmr,
                     int dest_rank, int kind, uint16_t signal,
                     CompHandler localComp, void *user_context);
/**
 * @brief Make progress on the communication backend. Thread-safe.
 */
bool progress(void);
/**
 * @brief Whether the calling thread must poll progress() regardless of
 * +backend_poll_thread (e.g. it is the only thread of its device that would).
 * Call after initThread.
 */
bool threadMustPoll(void);
/**
 * @brief Make progress until the backend has handed the network every
 * operation issued so far by this process and none of them still needs this
 * process to poll. Arriving messages are queued for their PEs as progress()
 * does; no Converse handler runs. Whenever the destinations take nothing for
 * 60 seconds it prints what is held, and then returns if mayGiveUp. Not to
 * be called from a completion handler.
 */
void flushSends(bool mayGiveUp);
/**
 * @brief Block until all nodes have reached this point. Thread-safe.
 */
void barrier(void);
/**
 * @brief Whether allreduceSumLong is available. True with no backend (one
 * process).
 */
bool canAllreduce(void);
/**
 * @brief Sum n longs over all nodes, in place; every node gets the sums. One
 * thread of every node calls it once. It polls the network while it waits,
 * as barrier() does. With no backend it leaves the values as they are.
 */
void allreduceSumLong(long *inout, int n);
/**
 * @brief Whether reconfigure is available: the backend can replace the set of
 * processes it reaches. False with no backend (one process).
 */
bool canReconfigure(void);
/**
 * @brief Change the set of processes. Every current process calls it, on one
 * thread, with nothing in flight between processes. survivors[i] is the
 * current node id of the process that becomes node i; newNodeId is this
 * process's index there, or -1 if it leaves. A process that stays returns when
 * every process that stays has the new set, with getMyNodeId and getNumNodes
 * updated. One that leaves must communicate no more and must call exitThread
 * and exit, which then does not wait for the others. newcomers has the
 * networkAddress of each process that takes a number after the survivors', the
 * same on every process. quiet, if not null, is called when nothing of the old
 * set is in flight here, with the addresses of all processes of the new set in
 * order; the newcomers then call join.
 */
typedef void (*QuietFn)(const std::vector<char> &table);
void reconfigure(const std::vector<int> &survivors, int newNodeId,
                 const std::vector<std::vector<char>> &newcomers,
                 QuietFn quiet);
/**
 * @brief This process's network address, for reconfigure and join in another
 * job. Its size is the same on every process.
 */
std::vector<char> networkAddress(void);
/**
 * @brief The name of the network provider in use (libfabric's), which two
 * processes must have in common to communicate.
 */
std::string networkProvider(void);
/**
 * @brief Make this process, a job of its own, node nodeId of a job of numNodes
 * processes whose addresses are in table. The others are in reconfigure.
 */
void join(const std::vector<char> &table, int numNodes, int nodeId);
/**
 * @brief Register a memory region
 */
mr_t registerMemory(void *addr, size_t size);
// Room for the network's message about a refused registration (why below).
// LCI's has at most 1023 characters and ends with the cause.
constexpr size_t kRegistrationErrorBytes = 1024;
/**
 * @brief Register mr now on the network device a transfer to the remote
 * buffer described by rkey (another process's getRMR) would use. False if
 * the network refused (some memory, e.g. some kinds of device memory, is
 * refused), with LCI's message in why if not null; a transfer of mr's buffer
 * to that buffer then aborts. True for MR_NULL, a region of 0 bytes, and a
 * backend that does not register memory. Costs one atomic load once
 * registered. On the calling thread; never inside a backend completion.
 */
bool ensureRegisteredFor(mr_t mr, const void *rkey, char *why = nullptr,
                         size_t whyBytes = 0);
/**
 * @brief getRMR, returning false instead of aborting where the network
 * refused to register mr on the device it exports (with LCI's message in
 * why if not null); addr is then not written. True for a backend that does
 * not register memory.
 */
bool tryGetRMR(mr_t mr, const void *base, void *addr, size_t size,
               char *why = nullptr, size_t whyBytes = 0);
/**
 * @brief For tests: a registration of memory on network device dev for which
 * refuses(addr, size, dev) returns true fails as a refused one does. Null
 * turns it off.
 */
using RegistrationRefuser = bool (*)(const void *addr, size_t size, int dev);
void setTestRegistrationRefuser(RegistrationRefuser refuses);
/**
 * @brief Serialize (the remote handle of) the memory region into memory buffer
 * @param mr Memory region to serialize
 * @param base The address a peer's remote_disp counts from (issueRput,
 * issueRputSignal); it lies in the region, and need not be its start
 * @param addr Address to write the serialized data
 * @param size Maximum size of the buffer
 * @return The number of bytes written to the buffer, or will be written to the
 * buffer if the size is not enough
 */
size_t getRMR(mr_t mr, const void *base, void *addr, size_t size);
/**
 * @brief Deregister a memory region
 */
void deregisterMemory(mr_t mr);

// A message block of nbytes: returns its data, CMI_ALLOC_ALIGN-aligned, with
// a CmiChunkHeader in front whose mr field is set; aborts if out of memory.
void *malloc(int nbytes);

// Frees a block from malloc, given its data.
void free(void* msg);

} // namespace comm_backend

#endif // RECONVERSE_COMM_BACKEND_H
