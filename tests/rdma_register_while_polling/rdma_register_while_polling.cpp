// Registering memory while another PE of the process polls the same LCI
// device (#346). Two processes of R >= 2 PEs, one device per process: rank 1
// of each process registers and deregisters a buffer many times, while rank 0
// sits idle in the scheduler, polling the device. On the OFI tcp provider both
// take the provider's progress lock, and on macOS the registrations starved
// unless polls gave way to them (+lci_poll_yields_to_mr, on there by default).
// The test fails if the registrations take more than 3 s in all (about 0.1 s
// when none of them waits).
//
// Usage: <launcher> -n 2 ./reconverse_rdma_register_while_polling +pe 2R
//        [registrations, default 10000]
#include "conv-rdma.h"
#include <converse.h>
#include <stdlib.h>

struct DoneMsg {
  char core[CmiMsgHeaderSizeBytes];
  int pe;
  double seconds;
};

static int doneIdx;
static int registrations = 10000;
static const size_t kBytes = 65536;
static const double kLimitSeconds = 3;
CpvStaticDeclare(int, registrarsDone);

static void doneHandler(void *msg) {
  DoneMsg *m = (DoneMsg *)msg;
  CmiPrintf("rdma_register_while_polling: PE %d: %d registrations in %.3f s\n",
            m->pe, registrations, m->seconds);
  CmiFree(msg);
  if (++CpvAccess(registrarsDone) < CmiNumNodes())
    return;
  CmiPrintf("rdma_register_while_polling: PASS\n");
  CmiExit(0);
}

static void registerLoop() {
  char *buf = (char *)malloc(kBytes);
  double start = CmiWallTimer();
  for (int i = 0; i < registrations; i++) {
    CmiNcpyBuffer b(buf, kBytes); // registers
    b.deregisterMem();
    if (CmiWallTimer() - start > kLimitSeconds)
      CmiAbort("rdma_register_while_polling: PE %d: %d of %d registrations "
               "took more than %.0f s\n",
               CmiMyPe(), i + 1, registrations, kLimitSeconds);
  }
  double seconds = CmiWallTimer() - start;
  free(buf);
  DoneMsg *m = (DoneMsg *)CmiAlloc(sizeof(DoneMsg));
  CmiSetHandler(m, doneIdx);
  m->pe = CmiMyPe();
  m->seconds = seconds;
  CmiSyncSendAndFree(0, sizeof(DoneMsg), m);
}

static void mymain(int argc, char **argv) {
  doneIdx = CmiRegisterHandler(doneHandler);
  CpvInitialize(int, registrarsDone);
  CpvAccess(registrarsDone) = 0;
  argc = CmiGetArgc(argv);
  if (argc > 1)
    registrations = atoi(argv[1]);
  // With one process there is no network, and nothing to register with.
  if (CmiNumNodes() != 2 || CmiMyNodeSize() < 2)
    CmiAbort("rdma_register_while_polling: needs 2 processes of at least 2 "
             "PEs each\n");

  // every PE registers its handler before anyone sends
  CmiBarrier();
  if (CmiMyRank() == 1)
    registerLoop();
}

int main(int argc, char **argv) {
  ConverseInit(argc, argv, (CmiStartFn)mymain, 0, 0);
  return 0;
}
