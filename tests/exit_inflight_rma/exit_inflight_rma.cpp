// Exit with gets and puts still in flight (reconverse-only reproducer).
//
// Every PE pairs with the PE of the same rank in the other process. Each owns
// two registered buffers for its peer: one to get from, one to put into. The
// PEs exchange the handles; on receiving its peer's, a PE issues several
// large gets from the peer's buffer, several puts and several puts with
// signal into the peer's other buffer, and leaves the scheduler at once,
// waiting for none of them, as a Charm++ program does that issues a CkGet
// without a counter in its last round and then calls CkExit
// (tests/charm++/persistent region_holds ... -nocounter -get).
//
// The backend's exit releases every registration of the process
// (deregisterAllMemory), the buffers above among them. A get or put still in
// flight then reads or writes a registration its target has closed: on AWS
// efa, which serves a get by a send from the target's registered buffer,
// the target's provider aborted ("Local memory registration is invalid");
// the tcp provider here failed it too, but not in every run ("Network
// completion failed for peer rank 0", lci::peer_failure_error, in
// free_device). So the test does not wait for a failure. Exit polls until
// LCI reports the process's devices drained, then holds a barrier with the
// other process, then releases the registrations. With +lci_send_stats each
// process prints how many local completions ran while it waited for the
// drain and how many after it (in the barrier or in free_device), which must
// be 0. If no process had a completion during the drain, nothing of the
// test's was still in flight when exit began, and the run checked nothing.
// check_exit_rma.sh judges the output, and reports such a run as skipped.
// The counts see local completions only, so they cannot show the one case
// exit does not wait for: a write with immediate data (a native put with
// signal, the last chunk of a rendezvous transfer) whose local completion
// means only that its source may be reused (README.md, Exit).
//
// Usage: <launcher> -n 2 ./exit_inflight_rma +pe 2R +lci_send_stats
//        [operations of each kind per PE, default 4]
//        [bytes per operation, default 16 MiB]
#include "conv-rdma.h"
#include <converse.h>
#include <stdlib.h>
#include <string.h>

struct ExchangeMsg {
  char core[CmiMsgHeaderSizeBytes];
  CmiNcpyBuffer getSrc; // for the peer to get from
  CmiNcpyBuffer putDst; // for the peer to put into
};

static int exchangeIdx;
static int count = 4;
static size_t bytes = 16 << 20;
static int kind = -1;

CpvStaticDeclare(int, peer);
CpvStaticDeclare(char *, src);       // owned for the peer's gets; puts' source
CpvStaticDeclare(char *, land);      // owned for the peer's puts
CpvStaticDeclare(char **, getDst);   // count buffers
CpvStaticDeclare(CmiNcpyBuffer, srcH);
CpvStaticDeclare(CmiNcpyBuffer *, getDstH);

// Nothing waits for the operations, so their completions do nothing.
static void ncpyAckHandler(void *) {}

static void signalHandler(void *, int, uint16_t, int, size_t) {}

static void exchangeHandler(void *msg) {
  ExchangeMsg *m = (ExchangeMsg *)msg;
  CmiNcpyBuffer peerSrc = m->getSrc, peerLand = m->putDst;
  CmiFree(msg);
  if (!peerSrc.isRegistered || !peerLand.isRegistered)
    CmiAbort("exit_inflight_rma: the peer's buffers are not registered\n");
  char ack = 0;
  for (int i = 0; i < count; i++) {
    CpvAccess(getDstH)[i].rdmaGet(peerSrc, 1, &ack, &ack);
    CpvAccess(srcH).rdmaPut(peerLand, 1, &ack, &ack);
    CmiNcpyBuffer s = CpvAccess(srcH);
    NcpyOperationInfo *info = s.createNcpyOpInfo(
        s, peerLand, 1, &ack, &ack, -1, CMK_DIRECT_API, nullptr);
    CmiIssueRputSignal(info, CpvAccess(peer), kind, (uint16_t)i);
  }
  if (CmiMyPe() == 0)
    CmiPrintf("exit_inflight_rma: %d PEs in %d processes, per PE %d gets, %d "
              "puts and %d puts with signal of %zu bytes "
              "(CmiIsPutSignalCapable() = %d), exiting now\n",
              CmiNumPes(), CmiNumNodes(), count, count, count, bytes,
              CmiIsPutSignalCapable());
  CsdExitScheduler();
}

static char *allocRegistered(CmiNcpyBuffer *h) {
  char *p = (char *)malloc(bytes);
  memset(p, CmiMyPe() + 1, bytes);
  *h = CmiNcpyBuffer(p, bytes);
  return p;
}

static void start(int argc, char **argv) {
  exchangeIdx = CmiRegisterHandler(exchangeHandler);
  argc = CmiGetArgc(argv);
  if (argc > 1) count = atoi(argv[1]);
  if (argc > 2) bytes = (size_t)atol(argv[2]);
  // Peers in one process would copy instead of going through the network.
  if (CmiNumNodes() != 2)
    CmiAbort("exit_inflight_rma: needs exactly 2 processes\n");
  if (count < 1 || bytes < 1)
    CmiAbort("exit_inflight_rma: needs at least 1 operation of 1 byte\n");

  CpvInitialize(int, peer);
  CpvInitialize(char *, src);
  CpvInitialize(char *, land);
  CpvInitialize(char **, getDst);
  CpvInitialize(CmiNcpyBuffer, srcH);
  CpvInitialize(CmiNcpyBuffer *, getDstH);
  CpvAccess(peer) = CmiNodeFirst(1 - CmiMyNode()) + CmiMyRank();
  CmiNcpyBuffer landH;
  CpvAccess(src) = allocRegistered(&CpvAccess(srcH));
  CpvAccess(land) = allocRegistered(&landH);
  CpvAccess(getDst) = new char *[count];
  CpvAccess(getDstH) = new CmiNcpyBuffer[count];
  for (int i = 0; i < count; i++)
    CpvAccess(getDst)[i] = allocRegistered(&CpvAccess(getDstH)[i]);

  CmiSetDirectNcpyAckHandler(ncpyAckHandler);
  if (CmiMyRank() == 0) kind = CmiRegisterRputSignalKind(signalHandler, nullptr);
  // every process has its kind and every PE its handlers before anyone sends
  CmiBarrier();

  ExchangeMsg *m = (ExchangeMsg *)CmiAlloc(sizeof(ExchangeMsg));
  CmiSetHandler(m, exchangeIdx);
  m->getSrc = CpvAccess(srcH);
  m->putDst = landH;
  CmiSyncSendAndFree(CpvAccess(peer), sizeof(ExchangeMsg), m);
}

int main(int argc, char **argv) {
  ConverseInit(argc, argv, start, 0, 0);
  return 0;
}
