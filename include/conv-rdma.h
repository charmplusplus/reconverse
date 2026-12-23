#ifndef _CONV_RDMA_H
#define _CONV_RDMA_H

#include "cmirdmautils.h"
#include <cstdint>
#include <functional>

/* Reconverse itself has no PUP dependency, but Charm++ builds on top of this
 * header and CkNcpyBuffer::pup() chains to CmiNcpyBuffer::pup(). pup.h is only
 * present on the include path when this header is consumed as part of a
 * Charm++ build (it is copied next to this file), so use its availability to
 * decide whether to expose the PUP'd form. */
#if defined(__has_include)
#if __has_include("pup.h")
#include "pup.h"
#define CMK_NCPY_HAS_PUP 1
#endif
#endif
#ifndef CMK_NCPY_HAS_PUP
#define CMK_NCPY_HAS_PUP 0
#endif

// User specified configuration
// TODO: move to a better location
extern bool CmiUseCopyBasedRDMA;

// LCI layer definition
#define CMK_REG_REQUIRED 1
// Charm++ consults this to know how many acknowledgements one Direct-API
// RDMA operation produces (ckrdma.C, zcQdIncrement): a one-sided layer
// completes a get or put with a single ack on the initiating PE, and the
// other side's callback is delivered by Charm++'s deregistration round trip.
// That is what the RMA path here does (CommRgetLocalHandler and
// CommRputLocalHandler invoke the ack once, with CMK_SRC_DEST_ACK). Left
// undefined, Charm++ counts two acks per operation, as for classic's
// copy-based layers (netlrts), and quiescence is never detected once a
// program has done one cross-process Direct-API transfer.
// The copy-based fallback (+nordma, or a backend without RMA) follows the
// same contract: putDataHandler raises the one ack on the initiating PE.
#define CMK_ONESIDED_IMPL 1
// Declaring a one-sided layer also switches on Charm++'s zerocopy broadcast
// of large readonly variables in charmxi-generated code (xi-Member.C), which
// needs CMK_ONESIDED_RO_THRESHOLD and the spanning-tree forwarding that
// CmiForwardNodeBcastMsg still stubs out here. Keep that feature off, so
// readonlies keep being packed inline as before, until it is supported.
#define CMK_ONESIDED_RO_DISABLE 1
// The local memory region handle (comm_backend::mr_t, 8 bytes) followed by
// what comm_backend::getRMR() writes for remote access: for the LCI backend a
// device index and one lci::rmr_t (4 + 4 + 24 bytes), whatever +lci_ndevices
// is. Must match CMK_NOCOPY_DIRECT_BYTES in charm-config.h.
#define CMK_NOCOPY_DIRECT_BYTES 40

/*********************************** Zerocopy Direct API
 * **********************************/
typedef void (*RdmaAckCallerFn)(void *token);

/* Support for Direct API */
void CmiSetRdmaCommonInfo(void *info, const void *ptr, int size);
int CmiGetRdmaCommonInfoSize(void);

void CmiSetRdmaBufferInfo(void *info, const void *ptr, int size,
                          unsigned short int mode);

// Function to set the ack handler for the Direct API
void CmiSetDirectNcpyAckHandler(RdmaAckCallerFn fn);

/* CmiIssueRget initiates an RDMA read operation, transferring 'size' bytes of
 * data from the address space of 'srcPe' to local address, 'destAddr'. When the
 * runtime invokes srcAck on the source (target), it indicates safety to
 * overwrite or free the srcAddr buffer. When the runtime invokes destAck on the
 * destination (initiator), it indicates that the data has been successfully
 * received in the destAddr buffer.
 */
void CmiIssueRget(NcpyOperationInfo *ncpyOpInfo);

/* CmiIssueRput initiates an RDMA write operation, transferring 'size' bytes of
 * data from the local address, 'srcAddr' to the address space of 'destPe'. When
 * the runtime invokes srcAck on the source (initiator), it indicates safety to
 * overwrite or free the srcAddr buffer. When the runtime invokes destAck on the
 * destination (target), it indicates that the data has been successfully
 * received in the destAddr buffer.
 */

void CmiIssueRput(NcpyOperationInfo *ncpyOpInfo);

/* Put with signal: a put whose arrival raises a handler in the destination's
 * process, after the data is visible there, with a 16-bit signal the initiator
 * chose. The signal names one of 65536 entries of one PE (destPe), and the
 * kind says what the entries are; puts of different kinds or to different PEs
 * share no signal values.
 *
 * The handler runs on whatever thread of the destination's process received
 * the signal, possibly not destPe's, so it must not block, and it must only
 * hand work on (CmiPushPE onto destPe, say). srcNode is the initiator's
 * process (numbered as CmiMyNodeGlobal() numbers it) and size the bytes
 * written, or -1 and 0 where that path does not know them: the LCI backend
 * reports neither for a write with immediate data, so code that needs the
 * length carries it with the data. */
class CmiNcpyBuffer;
typedef void (*CmiRputSignalHandler)(void *ctx, int destPe, uint16_t signal,
                                     int srcNode, size_t size);
#define CMI_PUT_SIGNAL_MAX 65535

/* Adds a kind of put signal and returns its number. The number is the one
 * the backend gives the kind (comm_backend::registerPutSignalKind), so Converse
 * and the backend share one numbering; where CmiIsPutSignalCapable() is 0 the
 * backend has no kinds, and Converse numbers them from 0 in registration
 * order. Collective: rank 0 of every process calls it, with the same kinds in
 * the same order, before any process issues a put of the new kind (follow it
 * with CmiBarrier(), say). */
int CmiRegisterRputSignalKind(CmiRputSignalHandler handler, void *ctx);

/* 1 when a put with signal between processes goes to the backend's
 * comm_backend::issueRputSignal (LCI: a write with immediate data, or, where
 * the provider has none, LCI's emulation: the write, then a zero-length
 * message with the signal). 0 when CmiIssueRputSignal sends the data and the
 * signal together in one Converse message to destPe, which copies the data
 * and then raises the handler: copy-based RDMA (+nordma, or a backend without
 * RMA), a backend without put with signal, or +lci_no_put_signal. That needs
 * no ordering between two operations, and costs a copy at each end. It is
 * never a put followed by a message after the put's local completion: an
 * injected put (LCI) completes locally when it is posted, so such a message
 * could overtake the data. */
int CmiIsPutSignalCapable(void);

/* CmiIssueRput, then the handler of `kind` with (destPe, signal) in the
 * process of ncpyOpInfo->destPe once the data has landed. destPe must be in
 * that process, and the destination buffer must be registered (the put goes
 * to the buffer's own address, as CmiIssueRput's does). The initiator's
 * acknowledgement is CmiIssueRput's: the Direct API ack handler on local
 * completion. Within a process the data is copied and the handler is called
 * from inside this call. A put of 0 bytes between processes is Converse's
 * message with the signal, whatever CmiIsPutSignalCapable() says. */
void CmiIssueRputSignal(NcpyOperationInfo *ncpyOpInfo, int destPe, int kind,
                        uint16_t signal);

/* A one-sided write with no operation record and no acknowledgement: the
 * src.cnt bytes at src.ptr go to dest.ptr + destOffset in dest's process,
 * where dest is a registered buffer as its owner described it and src a
 * registered one of this process. Nothing reports completion, so the source
 * must stay unchanged until something the caller arranged shows the data
 * has landed. Within a process it is a memcpy; with copy-based RDMA (+nordma,
 * a backend without RMA), a message whose handler copies the bytes. With
 * src.cnt == 0 it does nothing. */
void CmiRdmaPutRaw(const CmiNcpyBuffer &src, const CmiNcpyBuffer &dest,
                   size_t destOffset);

void CmiDeregisterMem(const void *ptr, void *info, int pe,
                      unsigned short int mode);

// Zero-copy buffers this process has registered (CmiSetRdmaBufferInfo) and
// not yet deregistered (CmiDeregisterMem): handles made with CMK_BUFFER_REG
// or CMK_BUFFER_PREREG, unregistered buffers registered for a transfer, an
// owner's registration of its buffer for a peer's transfer, and device memory
// registered the same way (Charm++'s device arenas). Not counted: persistent
// channels and the backend's message pool, which register through the backend
// directly. 0 when transfers are copy-based. For tests and diagnostics, e.g.
// to find registrations a program never releases.
long CmiRegisteredBuffers(void);

// Registrations of device buffers this process has made to keep between
// transfers (+nocopy_device_reg_cache): one per allocation, covering every
// buffer inside it, and again when its memory was freed and allocated anew.
// For tests and diagnostics.
long CmiDeviceRegistrationsMade(void);

// Of those, the ones not yet deregistered. For tests and diagnostics.
long CmiDeviceRegistrationsHeld(void);

// Ask the PE that owns the other side's buffer to deregister it and invoke its
// callback: Charm++ calls this from its Direct API acknowledgement handler for
// the buffer whose deregMode is CMK_BUFFER_DEREG. If ncpyOpInfo->freeMe is
// CMK_FREE_NCPYOPINFO the layer frees ncpyOpInfo here, so the caller must not
// touch it afterwards. The remote PE's acknowledgement carries opMode
// CMK_EM_API_SRC_ACK_INVOKE or CMK_EM_API_DEST_ACK_INVOKE and an info that
// lives inside the request message (freeMe cleared).
void CmiInvokeRemoteDeregAckHandler(int pe, NcpyOperationInfo *ncpyOpInfo);

#if CMK_USE_CMA
void CmiIssueRgetUsingCMA(const void *srcAddr, void *srcInfo, int srcPe,
                          const void *destAddr, void *destInfo, int destPe,
                          size_t size);

void CmiIssueRputUsingCMA(const void *destAddr, void *destInfo, int destPe,
                          const void *srcAddr, void *srcInfo, int srcPe,
                          size_t size);
#endif

// Allocation from pool
void *CmiRdmaAlloc(int size);

int CmiDoesCMAWork(void);
// Function declaration for supporting generic Direct Nocopy API
void CmiOnesidedDirectInit(void);

void CmiSetNcpyAckSize(int ackSize);

#ifndef CMK_NOCOPY_DIRECT_BYTES

#if defined(_WIN32)
#define CMK_NOCOPY_DIRECT_BYTES 1
/* It is required to declare CMK_NOCOPY_DIRECT_BYTES to 1 instead of 0
 * as this avoids the C2229 error (illegal zero-sized array)
 * for char layerInfo[CMK_NOCOPY_DIRECT_BYTES] which is seen for
 * a 0 sized array on VC++
 */
#else
#define CMK_NOCOPY_DIRECT_BYTES 0
#endif // end of if defined(_WIN32)

#endif // end of ifndef CMK_NOCOPY_DIRECT_BYTES

#ifndef CMK_COMMON_NOCOPY_DIRECT_BYTES
#define CMK_COMMON_NOCOPY_DIRECT_BYTES 0
#endif

// Represents the mode of host-side zerocopy transfer
// CkNcpyMode::MEMCPY indicates that the PEs are on the logical node and memcpy
// can be used CkNcpyMode::CMA indicates that the PEs are on the same physical
// node and CMA can be used CkNcpyMode::RDMA indicates that the neither MEMCPY
// or CMA can be used and REMOTE Direct Memory Access needs to be used
enum class CmiNcpyMode : char { MEMCPY, CMA, RDMA };

// Represents the completion status of the zerocopy transfer (used as a return
// value for CkNcpyBuffer::get & CkNcpyBuffer:::put) CMA and MEMCPY transfers
// complete instantly and return CkNcpyStatus::complete RDMA transfers use a
// remote asynchronous call and hence return CkNcpyStatus::incomplete
enum class CmiNcpyStatus : char { incomplete, complete };

// Represents the remote handler tag that should be invoked
// ncpyHandlerIdx::EM_ACK tag is used to remotely invoke CkRdmaEMAckHandler
// ncpyHandlerIdx::BCAST_ACK tag is used to remotely invoke
// CkRdmaEMBcastAckHandler ncpyHandlerIdx::CMA_DEREG_ACK is used to
// remotely invoke CkRdmaEMDeregAndAckHandler
enum class ncpyHandlerIdx : char {
  EM_ACK,
  BCAST_ACK,
  CMA_DEREG_ACK,
  CMA_DEREG_ACK_DIRECT,
  CMA_DEREG_ACK_ZC_PUP,
  CMA_DEREG_ACK_ZC_PUP_CUSTOM,
};

class CmiNcpyBuffer {

  // private:
public:
  // bool to indicate registration for current values of ptr and cnt on pe
  bool isRegistered;

// machine specific information about the buffer
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wpedantic"
#endif
  char layerInfo[CMK_COMMON_NOCOPY_DIRECT_BYTES + CMK_NOCOPY_DIRECT_BYTES];
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic pop
#endif

#if CMK_ERROR_CHECKING
  void checkRegModeIsValid() {
    if (regMode > CMK_BUFFER_NOREG)
      CmiAbort("checkRegModeIsValid: Invalid value for regMode!\n");
  }

  void checkDeregModeIsValid() {
    if (deregMode < CMK_BUFFER_DEREG || deregMode > CMK_BUFFER_NODEREG)
      CmiAbort("checkDeregModeIsValid: Invalid value for deregMode!\n");
  }
#endif

  // pointer to the buffer
  const void *ptr;

  // number of bytes
  size_t cnt;

  // home pe
  int pe;

  // regMode
  unsigned short int regMode;

  // deregMode
  unsigned short int deregMode;

  // reference pointer
  const void *ref;

  // ack handling pointer used for bcast and CMA p2p transfers
  const void *refAckInfo;

  // ipc specific
  void* deviceRdmaOpInfo;

  CmiNcpyBuffer()
      : isRegistered(false), ptr(NULL), cnt(0), pe(-1), regMode(CMK_BUFFER_REG),
        deregMode(CMK_BUFFER_DEREG), ref(NULL), refAckInfo(NULL) {}

  explicit CmiNcpyBuffer(const void *ptr_, size_t cnt_,
                         unsigned short int regMode_ = CMK_BUFFER_REG,
                         unsigned short int deregMode_ = CMK_BUFFER_DEREG) : deviceRdmaOpInfo(nullptr) {
    init(ptr_, cnt_, regMode_, deregMode_);
  }

  explicit CmiNcpyBuffer(const void *ptr_, size_t cnt_, void* deviceRdmaOpInfo_,
                         unsigned short int regMode_ = CMK_BUFFER_REG,
                         unsigned short int deregMode_ = CMK_BUFFER_DEREG) : deviceRdmaOpInfo(deviceRdmaOpInfo_) {
    init(ptr_, cnt_, regMode_, deregMode_);
  }

  void print() {
    CmiPrintf("[%d][%d][%d] CmiNcpyBuffer print: ptr:%p, size:%zu, pe:%d, "
              "regMode=%d, deregMode=%d, ref:%p, refAckInfo:%p\n",
              CmiMyPe(), CmiMyNode(), CmiMyRank(), ptr, cnt, pe, regMode,
              deregMode, ref, refAckInfo);
  }

  void init(const void *ptr_, size_t cnt_,
            unsigned short int regMode_ = CMK_BUFFER_REG,
            unsigned short int deregMode_ = CMK_BUFFER_DEREG) {
    ptr = ptr_;
    cnt = cnt_;
    pe = CmiMyPe();
    regMode = regMode_;
    deregMode = deregMode_;

    isRegistered = false;

#if CMK_ERROR_CHECKING
    // Ensure that regMode is valid
    checkRegModeIsValid();

    // Ensure that deregMode is valid
    checkDeregModeIsValid();
#endif

    ref = NULL;
    refAckInfo = NULL;

    // Register memory everytime new values are initialized
    if (cnt > 0)
      registerMem();
  }

  void setRef(const void *ref_) { ref = ref_; }

  const void *getRef() { return ref; }

  // Register(Pin) the memory for the buffer
  void registerMem() {
    // Check that this object is local when registerMem is called
    CmiAssert(CmiNodeOf(pe) == CmiMyNode());

    // Set machine layer information when regMode is not CMK_BUFFER_NOREG
    if (regMode != CMK_BUFFER_NOREG) {

      CmiSetRdmaCommonInfo(&layerInfo[0], ptr, cnt);

      /* Set the pointer layerInfo unconditionally for layers that don't require
       * pinning (MPI, PAMI) or if regMode is REG, PREREG on layers that require
       * pinning (GNI, Verbs, OFI, UCX) */
#if CMK_REG_REQUIRED
      if (regMode == CMK_BUFFER_REG || regMode == CMK_BUFFER_PREREG)
#endif
      {
        CmiSetRdmaBufferInfo(layerInfo + CmiGetRdmaCommonInfoSize(), ptr, cnt,
                             regMode);
        isRegistered = true;
      }
    }
  }

  void setMode(unsigned short int regMode_) { regMode = regMode_; }

  // Deregister(Unpin) the memory that is registered for the buffer
  void deregisterMem() {
    // Check that this object is local when deregisterMem is called
    CmiAssert(CmiNodeOf(pe) == CmiMyNode());

    if (isRegistered == false)
      return;

#if CMK_REG_REQUIRED
    if (regMode != CMK_BUFFER_NOREG) {
      CmiDeregisterMem(ptr, layerInfo + CmiGetRdmaCommonInfoSize(), pe,
                       regMode);
      isRegistered = false;
    }
#endif
  }

#if CMK_NCPY_HAS_PUP
  void pup(PUP::er &p) {
    p((char *)&ptr, sizeof(ptr));
    p((char *)&ref, sizeof(ref));
    p((char *)&refAckInfo, sizeof(refAckInfo));
    p | cnt;
    p | pe;
    p | regMode;
    p | deregMode;
    p | isRegistered;
    PUParray(p, layerInfo,
             CMK_COMMON_NOCOPY_DIRECT_BYTES + CMK_NOCOPY_DIRECT_BYTES);
  }
#endif

  void memcpyGet(CmiNcpyBuffer &source);
  void memcpyPut(CmiNcpyBuffer &destination);

#if CMK_USE_CMA
  void cmaGet(CmiNcpyBuffer &source);
  void cmaPut(CmiNcpyBuffer &destination);
#endif

  NcpyOperationInfo *createNcpyOpInfo(CmiNcpyBuffer &source,
                                      CmiNcpyBuffer &destination, int ackSize,
                                      char *srcAck, char *destAck, int rootNode,
                                      int opMode, void *refPtr);

  void rdmaGet(CmiNcpyBuffer &source, int ackSize, char *srcAck, char *destAck);
  void rdmaPut(CmiNcpyBuffer &destination, int ackSize, char *srcAck,
               char *destAck);

  friend inline void deregisterBuffer(CmiNcpyBuffer &buffInfo);
};

/***************************** Other Util *********************************/

void invokeZCPupHandler(void *ref, int pe);
inline void deregisterBuffer(CmiNcpyBuffer &buffInfo) {
  CmiDeregisterMem(buffInfo.ptr,
                   buffInfo.layerInfo + CmiGetRdmaCommonInfoSize(), buffInfo.pe,
                   buffInfo.regMode);
  buffInfo.isRegistered = false;
}
CmiNcpyMode findTransferMode(int srcPe, int destPe);
CmiNcpyMode findTransferModeWithNodes(int srcNode, int destNode);

// Converse message to invoke the Ncpy handler on a remote process
struct ncpyHandlerMsg {
  char cmicore[CmiMsgHeaderSizeBytes];
  ncpyHandlerIdx opMode;
  void *ref;
};

struct zcPupSourceInfo {
  CmiNcpyBuffer src;
  std::function<void(void *)> deallocate;
};

void zcPupDone(void *ref);
void zcPupHandler(ncpyHandlerMsg *msg);

zcPupSourceInfo *zcPupAddSource(CmiNcpyBuffer &src);
zcPupSourceInfo *zcPupAddSource(CmiNcpyBuffer &src,
                                std::function<void(void *)> deallocate);

void zcPupGet(CmiNcpyBuffer &src, CmiNcpyBuffer &dest);

#endif
