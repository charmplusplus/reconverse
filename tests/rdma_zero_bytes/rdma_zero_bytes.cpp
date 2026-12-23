// Zero-byte zero-copy operations between two processes. LCI refuses a put of
// 0 bytes (an assertion in every put function since LCI #247), and a 0-byte
// get from a source whose owner has not registered it reaches the owner as a
// put. A zero-length operation must complete without a network put, with the
// same acknowledgement a transfer would raise, and write nothing.
//
// Every PE pairs with the PE of the same rank in the other process and starts
// these operations on its peer's buffers:
//   1. get from a 0-byte unregistered source (the owner would put 0 bytes)
//   2. get of 0 bytes (the destination handle is empty) from a registered
//      16-byte source
//   3. put of 0 bytes into an unregistered 16-byte destination
//   4. put of 0 bytes into a registered 16-byte destination
//   5. put with signal of 0 bytes into that registered destination
//   6. get into this PE's registered 0-byte buffer from the peer's registered
//      16-byte source
//   7. get into that 0-byte buffer from the peer's registered 0-byte buffer
//   8. put from that 0-byte buffer into the peer's registered 0-byte buffer
//   9. CmiRdmaPutRaw of 0 bytes into the registered 16-byte destination
// Operations 1-8 must each raise exactly one acknowledgement, operation 5
// must raise its signal on the peer once, and when every PE has finished, no
// byte of any buffer may have changed.
//
// Each PE registers a 0-byte buffer with CmiSetRdmaBufferInfo (registerMem),
// as Charm++'s zero-copy post API does for an empty destination. The LCI
// backend registers such a region on no device (libfabric's efa provider
// refuses a registration of 0 bytes); the test checks that the handle's
// backend info does not name the buffer, as an LCI registration's rmr would
// (the registered 16-byte source must name its own, as a control), that the
// registration, its use in operations 6-8 and its deregistration complete,
// and that CmiRegisteredBuffers() counts it.
//
// After operation 1's acknowledgement the test asks the source's process to
// deregister the source (CmiInvokeRemoteDeregAckHandler), as Charm++'s
// entry-method completion does for a CK_BUFFER_DEREG source whether or not it
// is registered. The source was never registered, so nothing may be
// deregistered: the request must come back once as a source acknowledgement,
// and each process must still hold exactly the registrations of its PEs' two
// registered 16-byte buffers and its registered 0-byte buffer
// (CmiRegisteredBuffers()), and after each PE deregisters its 0-byte buffer,
// only the two 16-byte buffers.
//
// Usage: <launcher> -n 2 ./rdma_zero_bytes +pe 2R
#include "conv-rdma.h"
#include <converse.h>
#include <stdlib.h>
#include <string.h>

enum { kOps = 8, kBytes = 16, kSignal = 7 };

// Carried as the operation's ack. A get from an unregistered source completes
// on the source's process when it is a real transfer, so the ack is routed
// back to the initiator by message wherever it runs.
struct Ack {
  int op;
  int initiator;
};

struct ExchangeMsg {
  char core[CmiMsgHeaderSizeBytes];
  CmiNcpyBuffer srcEmptyUnreg; // 0 bytes, unregistered
  CmiNcpyBuffer srcReg;        // 16 bytes, registered
  CmiNcpyBuffer dstUnreg;      // 16 bytes, unregistered
  CmiNcpyBuffer dstReg;        // 16 bytes, registered
  CmiNcpyBuffer emptyReg;      // 0 bytes, registered
};

struct AckMsg {
  char core[CmiMsgHeaderSizeBytes];
  Ack ack;
};

struct SignalMsg {
  char core[CmiMsgHeaderSizeBytes];
  int signal;
  int srcNode;
  size_t size;
};

static int exchangeIdx, ackIdx, deregAckIdx, signalIdx, doneIdx, checkIdx,
    reportIdx, countIdx, finalIdx;
static int kind = -1;

CpvStaticDeclare(int, peer);
CpvStaticDeclare(char *, owned);  // 4 x 16 bytes the peer reads or writes
CpvStaticDeclare(char *, local);  // 16 bytes behind this PE's empty handles
CpvStaticDeclare(CmiNcpyBuffer, srcEmptyUnregH);
CpvStaticDeclare(CmiNcpyBuffer, srcRegH);
CpvStaticDeclare(CmiNcpyBuffer, dstUnregH);
CpvStaticDeclare(CmiNcpyBuffer, dstRegH);
CpvStaticDeclare(CmiNcpyBuffer, emptyH);
CpvStaticDeclare(CmiNcpyBuffer, emptyRegH);
CpvStaticDeclare(unsigned, acked); // bit op-1 for each ack received
CpvStaticDeclare(int, signals);
CpvStaticDeclare(int, deregAcks);
CpvStaticDeclare(int, pesDone);
CpvStaticDeclare(int, reports);
CpvStaticDeclare(int, finals);

static char pattern(int owner, size_t i) {
  return (char)((owner * 31 + i + 1) & 0xff);
}

static void fill(char *buf, size_t n) {
  for (size_t i = 0; i < n; i++)
    buf[i] = pattern(CmiMyPe(), i);
}

static void check(const char *what, const char *buf, size_t n) {
  for (size_t i = 0; i < n; i++)
    if (buf[i] != pattern(CmiMyPe(), i))
      CmiAbort("rdma_zero_bytes: PE %d: byte %zu of %s is %d, expected %d: a "
               "zero-byte operation wrote it\n", CmiMyPe(), i, what, buf[i],
               pattern(CmiMyPe(), i));
}

static void maybeDone() {
  if (CpvAccess(acked) != (1u << kOps) - 1 || CpvAccess(signals) != 1 ||
      CpvAccess(deregAcks) != 1)
    return;
  void *done = CmiAlloc(CmiMsgHeaderSizeBytes);
  CmiSetHandler(done, doneIdx);
  CmiSyncSendAndFree(0, CmiMsgHeaderSizeBytes, done);
}

static void exchangeHandler(void *msg) {
  ExchangeMsg *m = (ExchangeMsg *)msg;
  CmiNcpyBuffer srcEmptyUnreg = m->srcEmptyUnreg, srcReg = m->srcReg;
  CmiNcpyBuffer dstUnreg = m->dstUnreg, dstReg = m->dstReg;
  CmiNcpyBuffer peerEmptyReg = m->emptyReg;
  CmiFree(msg);
  if (srcEmptyUnreg.isRegistered || dstUnreg.isRegistered ||
      !srcReg.isRegistered || !dstReg.isRegistered ||
      !peerEmptyReg.isRegistered)
    CmiAbort("rdma_zero_bytes: the peer's handles are not registered as "
             "expected\n");
  // Every PE registered its buffers before the barrier, and nothing is
  // deregistered before checkHandler.
  long want = CmiUseCopyBasedRDMA ? 0 : 3L * CmiMyNodeSize();
  if (CmiMyRank() == 0 && CmiRegisteredBuffers() != want)
    CmiAbort("rdma_zero_bytes: process %d holds %ld registrations, expected "
             "%ld: two 16-byte buffers and one 0-byte buffer per PE\n",
             CmiMyNode(), CmiRegisteredBuffers(), want);
  CmiNcpyBuffer &empty = CpvAccess(emptyH);
  CmiNcpyBuffer &emptyReg = CpvAccess(emptyRegH);
  Ack a[kOps];
  for (int op = 0; op < kOps; op++)
    a[op] = Ack{op + 1, CmiMyPe()};
  empty.rdmaGet(srcEmptyUnreg, sizeof(Ack), (char *)&a[0], (char *)&a[0]);
  empty.rdmaGet(srcReg, sizeof(Ack), (char *)&a[1], (char *)&a[1]);
  empty.rdmaPut(dstUnreg, sizeof(Ack), (char *)&a[2], (char *)&a[2]);
  empty.rdmaPut(dstReg, sizeof(Ack), (char *)&a[3], (char *)&a[3]);
  NcpyOperationInfo *info = empty.createNcpyOpInfo(
      empty, dstReg, sizeof(Ack), (char *)&a[4], (char *)&a[4], -1,
      CMK_DIRECT_API, nullptr);
  CmiIssueRputSignal(info, CpvAccess(peer), kind, kSignal);
  emptyReg.rdmaGet(srcReg, sizeof(Ack), (char *)&a[5], (char *)&a[5]);
  emptyReg.rdmaGet(peerEmptyReg, sizeof(Ack), (char *)&a[6], (char *)&a[6]);
  emptyReg.rdmaPut(peerEmptyReg, sizeof(Ack), (char *)&a[7], (char *)&a[7]);
  CmiRdmaPutRaw(empty, dstReg, 0);
}

// Runs where the operation completed; routes the ack to its initiator. For
// operation 1 it then asks the source's process to deregister the source;
// that request returns here, on the source, as CMK_EM_API_SRC_ACK_INVOKE.
static void ncpyAckHandler(void *context) {
  NcpyOperationInfo *info = (NcpyOperationInfo *)context;
  AckMsg *m = (AckMsg *)CmiAlloc(sizeof(AckMsg));
  memcpy(&m->ack, info->srcAck, sizeof(Ack));
  Ack ack = m->ack;
  bool deregReturn = info->opMode == CMK_EM_API_SRC_ACK_INVOKE;
  CmiSetHandler(m, deregReturn ? deregAckIdx : ackIdx);
  CmiSyncSendAndFree(ack.initiator, sizeof(AckMsg), m);
  if (!deregReturn && ack.op == 1)
    CmiInvokeRemoteDeregAckHandler(info->srcPe, info);
}

static void deregAckHandler(void *msg) {
  Ack ack = ((AckMsg *)msg)->ack;
  CmiFree(msg);
  if (ack.op != 1 || ack.initiator != CmiMyPe())
    CmiAbort("rdma_zero_bytes: PE %d got a deregistration ack for op %d of "
             "PE %d\n", CmiMyPe(), ack.op, ack.initiator);
  if (++CpvAccess(deregAcks) > 1)
    CmiAbort("rdma_zero_bytes: PE %d: the deregistration came back twice\n",
             CmiMyPe());
  maybeDone();
}

static void ackHandler(void *msg) {
  Ack ack = ((AckMsg *)msg)->ack;
  CmiFree(msg);
  if (ack.op < 1 || ack.op > kOps || ack.initiator != CmiMyPe())
    CmiAbort("rdma_zero_bytes: PE %d got an ack for op %d of PE %d\n",
             CmiMyPe(), ack.op, ack.initiator);
  unsigned bit = 1u << (ack.op - 1);
  if (CpvAccess(acked) & bit)
    CmiAbort("rdma_zero_bytes: PE %d: op %d acknowledged twice\n", CmiMyPe(),
             ack.op);
  CpvAccess(acked) |= bit;
  maybeDone();
}

// The put with signal's handler, in the destination's process.
static void signalHandler(void *, int destPe, uint16_t signal, int srcNode,
                          size_t size) {
  SignalMsg *m = (SignalMsg *)CmiAlloc(sizeof(SignalMsg));
  CmiSetHandler(m, signalIdx);
  m->signal = signal;
  m->srcNode = srcNode;
  m->size = size;
  CmiSyncSendAndFree(destPe, sizeof(SignalMsg), m);
}

static void signalArrived(void *msg) {
  SignalMsg *m = (SignalMsg *)msg;
  if (m->signal != kSignal || m->size != 0)
    CmiAbort("rdma_zero_bytes: PE %d: signal %d of %zu bytes, expected %d of "
             "0 bytes\n", CmiMyPe(), m->signal, m->size, (int)kSignal);
  CmiFree(msg);
  if (++CpvAccess(signals) > 1)
    CmiAbort("rdma_zero_bytes: PE %d: the signal arrived twice\n", CmiMyPe());
  maybeDone();
}

// On PE 0: every operation of every PE has completed.
static void doneHandler(void *msg) {
  CmiFree(msg);
  if (++CpvAccess(pesDone) < CmiNumPes())
    return;
  void *m = CmiAlloc(CmiMsgHeaderSizeBytes);
  CmiSetHandler(m, checkIdx);
  CmiSyncBroadcastAllAndFree(CmiMsgHeaderSizeBytes, m);
}

// On every PE, once every PE has finished: no peer uses this PE's 0-byte
// registered buffer any more, so it is deregistered here.
static void checkHandler(void *msg) {
  CmiFree(msg);
  check("the buffers the peer used", CpvAccess(owned), 4 * kBytes);
  check("the buffer behind the empty handles", CpvAccess(local), kBytes);
  CpvAccess(emptyRegH).deregisterMem();
  void *r = CmiAlloc(CmiMsgHeaderSizeBytes);
  CmiSetHandler(r, reportIdx);
  CmiSyncSendAndFree(0, CmiMsgHeaderSizeBytes, r);
}

// On PE 0: every PE has deregistered its 0-byte buffer; each process's first
// PE counts what its process still holds.
static void reportHandler(void *msg) {
  CmiFree(msg);
  if (++CpvAccess(reports) < CmiNumPes())
    return;
  for (int n = 0; n < CmiNumNodes(); n++) {
    void *m = CmiAlloc(CmiMsgHeaderSizeBytes);
    CmiSetHandler(m, countIdx);
    CmiSyncSendAndFree(CmiNodeFirst(n), CmiMsgHeaderSizeBytes, m);
  }
}

static void countHandler(void *msg) {
  CmiFree(msg);
  long want = CmiUseCopyBasedRDMA ? 0 : 2L * CmiMyNodeSize();
  if (CmiRegisteredBuffers() != want)
    CmiAbort("rdma_zero_bytes: process %d holds %ld registrations, expected "
             "%ld: the 0-byte buffers were not deregistered once each, or a "
             "buffer that was never registered was deregistered\n",
             CmiMyNode(), CmiRegisteredBuffers(), want);
  void *f = CmiAlloc(CmiMsgHeaderSizeBytes);
  CmiSetHandler(f, finalIdx);
  CmiSyncSendAndFree(0, CmiMsgHeaderSizeBytes, f);
}

static void finalHandler(void *msg) {
  CmiFree(msg);
  if (++CpvAccess(finals) < CmiNumNodes())
    return;
  CmiPrintf("rdma_zero_bytes: %d PEs: every zero-byte get and put "
            "acknowledged once, nothing written PASS\n", CmiNumPes());
  CmiExit(0);
}

// Whether a registered handle's backend info names its buffer. The LCI
// backend writes the 8-byte mr_t and then a WireRMR {device, reserved, rmr},
// whose rmr.base is the buffer's address (getRMR's base): the registered
// address for a host buffer, and inside the registration where the device
// registrations kept cover a whole allocation; a region it did not register
// with LCI leaves the rmr zero. Scans words 1-4 of the 40 bytes; layerInfo
// follows a bool and is unaligned, so each word is copied out.
static bool exportsAddress(const CmiNcpyBuffer &h) {
  const char *info = h.layerInfo + CmiGetRdmaCommonInfoSize();
  uintptr_t want = (uintptr_t)h.ptr;
  for (size_t off = 8; off + sizeof(uintptr_t) <= CMK_NOCOPY_DIRECT_BYTES;
       off += sizeof(uintptr_t)) {
    uintptr_t word;
    memcpy(&word, info + off, sizeof(word));
    if (word == want)
      return true;
  }
  return false;
}

static void mymain(int argc, char **argv) {
  exchangeIdx = CmiRegisterHandler(exchangeHandler);
  ackIdx = CmiRegisterHandler(ackHandler);
  deregAckIdx = CmiRegisterHandler(deregAckHandler);
  signalIdx = CmiRegisterHandler(signalArrived);
  doneIdx = CmiRegisterHandler(doneHandler);
  checkIdx = CmiRegisterHandler(checkHandler);
  reportIdx = CmiRegisterHandler(reportHandler);
  countIdx = CmiRegisterHandler(countHandler);
  finalIdx = CmiRegisterHandler(finalHandler);
  // Peers in the same process would take the memcpy shortcut.
  if (CmiNumNodes() != 2)
    CmiAbort("rdma_zero_bytes: needs exactly 2 processes\n");

  CpvInitialize(int, peer);
  CpvInitialize(char *, owned);
  CpvInitialize(char *, local);
  CpvInitialize(CmiNcpyBuffer, srcEmptyUnregH);
  CpvInitialize(CmiNcpyBuffer, srcRegH);
  CpvInitialize(CmiNcpyBuffer, dstUnregH);
  CpvInitialize(CmiNcpyBuffer, dstRegH);
  CpvInitialize(CmiNcpyBuffer, emptyH);
  CpvInitialize(CmiNcpyBuffer, emptyRegH);
  CpvInitialize(unsigned, acked);
  CpvInitialize(int, signals);
  CpvInitialize(int, deregAcks);
  CpvInitialize(int, pesDone);
  CpvInitialize(int, reports);
  CpvInitialize(int, finals);
  CpvAccess(acked) = 0;
  CpvAccess(signals) = CpvAccess(pesDone) = CpvAccess(reports) = 0;
  CpvAccess(finals) = 0;
  CpvAccess(deregAcks) = 0;
  CpvAccess(peer) = CmiNodeFirst(1 - CmiMyNode()) + CmiMyRank();

  char *owned = (char *)malloc(4 * kBytes);
  char *local = (char *)malloc(kBytes);
  fill(owned, 4 * kBytes);
  fill(local, kBytes);
  CpvAccess(owned) = owned;
  CpvAccess(local) = local;
  CpvAccess(srcEmptyUnregH) =
      CmiNcpyBuffer(owned, 0, CMK_BUFFER_UNREG, CMK_BUFFER_NODEREG);
  CpvAccess(srcRegH) = CmiNcpyBuffer(owned + kBytes, kBytes, CMK_BUFFER_REG,
                                     CMK_BUFFER_NODEREG);
  CpvAccess(dstUnregH) = CmiNcpyBuffer(owned + 2 * kBytes, kBytes,
                                       CMK_BUFFER_UNREG, CMK_BUFFER_NODEREG);
  CpvAccess(dstRegH) = CmiNcpyBuffer(owned + 3 * kBytes, kBytes,
                                     CMK_BUFFER_REG, CMK_BUFFER_NODEREG);
  CpvAccess(emptyH) =
      CmiNcpyBuffer(local, 0, CMK_BUFFER_UNREG, CMK_BUFFER_NODEREG);
  // init registers only a nonempty buffer; registerMem calls
  // CmiSetRdmaBufferInfo with 0 bytes
  CpvAccess(emptyRegH) =
      CmiNcpyBuffer(local, 0, CMK_BUFFER_REG, CMK_BUFFER_NODEREG);
  CpvAccess(emptyRegH).registerMem();
  if (!CpvAccess(emptyRegH).isRegistered)
    CmiAbort("rdma_zero_bytes: the 0-byte buffer is not registered\n");
  if (!CmiUseCopyBasedRDMA) {
    if (!exportsAddress(CpvAccess(srcRegH)))
      CmiAbort("rdma_zero_bytes: the registered 16-byte source's backend "
               "info does not name its address, so the 0-byte check below "
               "would test nothing\n");
    if (exportsAddress(CpvAccess(emptyRegH)))
      CmiAbort("rdma_zero_bytes: the 0-byte buffer was registered with LCI "
               "(its rmr names the buffer); libfabric's efa refuses that\n");
  }
  CmiSetDirectNcpyAckHandler(ncpyAckHandler);
  if (CmiMyRank() == 0)
    kind = CmiRegisterRputSignalKind(signalHandler, nullptr);

  // every PE of both processes registers its handlers and the signal kind
  // before anyone sends
  CmiBarrier();

  ExchangeMsg *m = (ExchangeMsg *)CmiAlloc(sizeof(ExchangeMsg));
  CmiSetHandler(m, exchangeIdx);
  m->srcEmptyUnreg = CpvAccess(srcEmptyUnregH);
  m->srcReg = CpvAccess(srcRegH);
  m->dstUnreg = CpvAccess(dstUnregH);
  m->dstReg = CpvAccess(dstRegH);
  m->emptyReg = CpvAccess(emptyRegH);
  CmiSyncSendAndFree(CpvAccess(peer), sizeof(ExchangeMsg), m);
}

int main(int argc, char **argv) {
  ConverseInit(argc, argv, (CmiStartFn)mymain, 0, 0);
  return 0;
}
