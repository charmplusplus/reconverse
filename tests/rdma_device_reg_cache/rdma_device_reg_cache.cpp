// The registrations of device buffers that CmiSetRdmaBufferInfo keeps
// (doc/internals/rdma.md), with the mock device operations: a buffer counts as
// device memory and has an allocation id, and is host memory to the network.
//
// Process 0 owns the sources and process 1 the destinations of a series of
// zero-copy transfers. Both do the same with their own buffers at every
// step: make a handle, which registers the buffer, transfer, release the
// handle. Every step checks the bytes, the registrations made so far in
// each process (CmiDeviceRegistrationsMade), the ones it holds
// (CmiDeviceRegistrationsHeld) while the handles are held and after their
// release, that no handle is left (CmiRegisteredBuffers), and which
// registration (mr) each handle got: a hit gets the kept one, a new
// allocation never gets a freed one's.
//
//   step 0-7    one buffer                              registered once
//   step 8      freed, allocated again at its address   registered again
//   step 9      the same, with step 8's handle released only after the new
//               one is made                             registered again
//   step 10-17  two buffers in turn                     each once, or at every
//                                                       step if one is kept
//   step 18     one of them while the other's handle is held
//   step 19     that one freed while its handle is held, not allocated again,
//               and a third buffer elsewhere: the miss drops the freed
//               entry, which makes room for it when one is kept
//   step 20     the third buffer again                  kept
//   step 21     the third buffer freed and allocated again at its address,
//               not used, and a fourth buffer elsewhere: the miss finds the
//               third's id changed and drops its entry
//   step 22-26  one allocation: three lengths from its start, then two
//               slices inside it                        registered once
//   step 27     a put (rdmaPut) into a slice inside it
//   step 28     a put with signal (CmiIssueRputSignal) into a slice; the
//               signal's handler in process 1 reports it
//   step 29     CmiRdmaPutRaw of kRawBytes at kRawDisp into a slice; process
//               1 reads the bytes until they are there
// Steps 0-26 are gets by process 1, 27-29 puts by process 0. From step 22
// on, every byte of the allocation outside the step's bytes must stay 0, so
// a put that lands at the allocation's start, not at its slice, fails.
//
// With a whole-allocation limit below the allocation of steps 22-29
// (+nocopy_device_reg_whole_max_mb, given to the test too), an entry covers
// one buffer: steps 23 and 24 hit step 22's, each later step makes its own,
// and one that overlaps another buffer's entry replaces it.
//
// Usage: <launcher> -n 2 ./rdma_device_reg_cache <kept> [<whole max MiB>]
//        +pe 2 +nocopy_device_reg_cache <kept>
//        [+nocopy_device_reg_whole_max_mb <whole max MiB>], with 0, 1 or at
//        least 2 kept
#include "conv-rdma.h"
#include "conv-region.h"
#include <converse.h>
#include <stdlib.h>
#include <string.h>

static const int kBytes = 65536;
static const int kSteps = 30;
static const int kAllocE = 2 << 20; // the allocation of steps 22-29
static const int kPutStep = 27, kSignalStep = 28, kRawStep = 29;
static const int kRawDisp = 1000, kRawBytes = kBytes / 4;

struct StepMsg {
  char core[CmiMsgHeaderSizeBytes];
  int step;
  CmiNcpyBuffer src, dest;
};

static int getIdx, putIdx, landedIdx, nextIdx, recheckIdx;
static int signalKind;
static double rawSince;
static int kept;
static bool capped; // the allocation of steps 22-29 is over the limit

// This process's side; it has one PE.
static const CmiDeviceOps *ops;
static char *bufA, *bufB, *bufC, *bufD, *bufF, *bufE;
static CmiNcpyBuffer handle, held;
static bool holding = false;
static void *stepMr[kSteps], *heldMr, *prevHeldMr;

static char pattern(int step, int i) { return (char)((step * 29 + i) & 0xff); }

// Where a step's buffer starts in its allocation, and its length.
static int stepOffset(int step) {
  switch (step) {
  case 25: return kBytes;
  case 26: return 2 * kBytes + 512;
  case 27: return kBytes + 512;
  case 28: return kBytes + 1024;
  case 29: return 2 * kBytes + 512;
  default: return 0;
  }
}
static int stepBytes(int step) {
  return step == 23 ? kBytes / 2 : step == 24 ? kBytes / 4 : kBytes;
}

// Byte i of the allocation of steps 22-29 after the step's transfer.
static char expectedAt(int step, int i) {
  int from = stepOffset(step) + (step == kRawStep ? kRawDisp : 0);
  int n = step == kRawStep ? kRawBytes : stepBytes(step);
  return i >= from && i < from + n ? pattern(step, i - from) : 0;
}

static CmiNcpyBuffer registered(char *p, int bytes = kBytes) {
  return CmiNcpyBuffer(p, bytes, CMK_BUFFER_REG, CMK_BUFFER_NODEREG);
}

// The backend registration a handle carries.
static void *mrOf(const CmiNcpyBuffer &b) {
  void *mr;
  memcpy(&mr, b.layerInfo + CmiGetRdmaCommonInfoSize(), sizeof(mr));
  return mr;
}

// Frees p and allocates the same size, which the mock places at p again.
static char *reallocated(char *p) {
  ops->freeDevice(p);
  char *q = (char *)ops->allocDevice(kBytes, 0);
  if (q != p)
    CmiAbort("rdma_device_reg_cache: allocated again at %p, not at %p: the "
             "test would not see a stale registration\n", (void *)q, (void *)p);
  return q;
}

static long expectedMade(int step) {
  if (kept == 0) return 0;
  if (step < 8) return 1;
  if (step < 10) return step - 6; // 2, 3
  if (kept >= 2 && capped && step >= 25) return step - 16; // 9 to 13
  if (kept >= 2)
    return step == 10 ? 4 : step < 19 ? 5 : step < 21 ? 6 : step < 22 ? 7 : 8;
  if (step < 18) return step - 6;
  if (step == 21) return 14;
  if (step >= 22) return capped ? 14 : 15;
  return step == 18 ? 12 : 13; // 18: the held one; the other's own
}

// Registrations held: while the step's handles are, and after their release.
static long expectedLive(int step, bool handlesHeld) {
  if (kept == 0) return 0;
  if (kept == 1) return handlesHeld && (step == 9 || step == 19) ? 2 : 1;
  if (step < 9) return 1;
  if (step == 9) return handlesHeld ? 2 : 1;
  if (step == 10) return 1;
  if (step == 19 && handlesHeld) return 3; // the freed one, held; two others
  if (capped && step >= 22) { // C, F and the entries of steps 22-29's buffers
    static const int live[] = {3, 3, 3, 4, 5, 5, 4, 4};
    return live[step - 22];
  }
  if (step >= 22) return 3;
  return 2;
}

static void checkCounts(int step, bool handlesHeld) {
  long made = CmiDeviceRegistrationsMade();
  long live = CmiDeviceRegistrationsHeld();
  if (made != expectedMade(step))
    CmiAbort("rdma_device_reg_cache: process %d step %d: %ld registrations of "
             "device buffers were kept, expected %ld\n", CmiMyNode(), step,
             made, expectedMade(step));
  if (live != expectedLive(step, handlesHeld))
    CmiAbort("rdma_device_reg_cache: process %d step %d: %ld registrations of "
             "device buffers are held %s, expected %ld\n", CmiMyNode(), step,
             live, handlesHeld ? "with the handles" : "after the release",
             expectedLive(step, handlesHeld));
}

static void sameMr(int step, void *got, void *want, const char *what) {
  if (got != want)
    CmiAbort("rdma_device_reg_cache: process %d step %d: %s got registration "
             "%p, expected the kept %p\n", CmiMyNode(), step, what, got, want);
}

static void otherMr(int step, void *got, void *old, const char *what) {
  if (got == old)
    CmiAbort("rdma_device_reg_cache: process %d step %d: %s got registration "
             "%p, which belongs to a freed allocation\n", CmiMyNode(), step,
             what, got);
}

// Which registration each handle of the step got.
static void checkMrs(int step) {
  if (kept == 0) return;
  void *mr = stepMr[step];
  if (step >= 1 && step <= 7) sameMr(step, mr, stepMr[0], "the buffer");
  if (step == 8 || step == 10)
    otherMr(step, mr, stepMr[step - 1], "the new allocation");
  if (step == 9) {
    sameMr(step, heldMr, stepMr[8], "the held handle");
    otherMr(step, mr, heldMr, "the new allocation");
  }
  if (kept >= 2 && step >= 12 && step <= 17)
    sameMr(step, mr, stepMr[step - 2], "the buffer");
  if (kept >= 2 && step == 18) {
    sameMr(step, heldMr, stepMr[16], "the held handle");
    sameMr(step, mr, stepMr[17], "the buffer");
  }
  if (step == 19) {
    sameMr(step, heldMr, prevHeldMr, "the held handle");
    otherMr(step, mr, heldMr, "the third buffer");
  }
  if (step == 20) sameMr(step, mr, stepMr[19], "the third buffer");
  if (step == 21) otherMr(step, mr, stepMr[20], "the fourth buffer");
  if (step > 22 && (!capped || step <= 24))
    sameMr(step, mr, stepMr[22], "a buffer in the allocation");
}

// The buffer of a step, with handle its registration.
static char *prepare(int step) {
  char *p = bufA;
  prevHeldMr = heldMr;
  if (step == 8) {
    p = bufA = reallocated(bufA);
  } else if (step == 9) {
    held = registered(bufA); // a second user of step 8's registration
    holding = true;
    p = bufA = reallocated(bufA);
  } else if (step == 10) {
    ops->freeDevice(bufA);
    bufB = (char *)ops->allocDevice(kBytes, 0);
    bufC = (char *)ops->allocDevice(kBytes, 0);
  }
  if (step >= 10) p = step % 2 == 0 ? bufB : bufC;
  if (step == 18 || step == 19) {
    held = registered(bufB);
    holding = true;
    p = bufC;
  }
  if (step == 19) {
    ops->freeDevice(bufB); // not allocated again
    bufD = (char *)ops->allocDevice(kBytes + 4096, 0); // not at bufB
    p = bufD;
  }
  if (step == 20) p = bufD;
  if (step == 21) {
    // the mock holds one freed block for an allocation of its size: bufD's
    ops->freeDevice(bufD);
    char *q = (char *)ops->allocDevice(kBytes + 4096, 0);
    if (q != bufD)
      CmiAbort("rdma_device_reg_cache: allocated again at %p, not at %p\n",
               (void *)q, (void *)bufD);
    p = bufF = (char *)ops->allocDevice(kBytes + 8192, 0);
  }
  if (step == 22) bufE = (char *)ops->allocDevice(kAllocE, 0);
  if (step >= 22) p = bufE + stepOffset(step);
  handle = registered(p, stepBytes(step));
  stepMr[step] = mrOf(handle);
  if (holding) heldMr = mrOf(held);
  checkMrs(step);
  checkCounts(step, true);
  if (step == 9) { // the freed buffer's last handle
    held.deregisterMem();
    holding = false;
  }
  return p;
}

static void release(int step) {
  handle.deregisterMem();
  if (holding) held.deregisterMem();
  holding = false;
  if (CmiRegisteredBuffers() != 0)
    CmiAbort("rdma_device_reg_cache: process %d step %d: %ld handles are "
             "registered after their release\n", CmiMyNode(), step,
             CmiRegisteredBuffers());
  checkCounts(step, false);
}

// Process 0: the source of a step.
static void startStep(int step) {
  char *p = prepare(step);
  for (int i = 0; i < stepBytes(step); i++) p[i] = pattern(step, i);
  StepMsg *m = (StepMsg *)CmiAlloc(sizeof(StepMsg));
  CmiSetHandler(m, getIdx);
  m->step = step;
  m->src = handle;
  CmiSyncSendAndFree(1, sizeof(StepMsg), m);
}

static char *landing;

// Process 1: gets it.
static void getHandler(void *msg) {
  StepMsg *m = (StepMsg *)msg;
  int step = m->step;
  landing = prepare(step);
  if (step >= 22)
    memset(bufE, 0, kAllocE);
  else
    memset(landing, 0, kBytes);
  if (step >= kPutStep) { // process 0 puts into this handle
    m->dest = handle;
    CmiSetHandler(m, putIdx);
    CmiSyncSendAndFree(0, sizeof(StepMsg), m);
    if (step == kRawStep) { // nothing reports a raw put: look at the bytes
      rawSince = CmiWallTimer();
      StepMsg *r = (StepMsg *)CmiAlloc(sizeof(StepMsg));
      r->step = kRawStep;
      CmiSetHandler(r, recheckIdx);
      CmiSyncSendAndFree(1, sizeof(StepMsg), r);
    }
    return;
  }
  handle.rdmaGet(m->src, sizeof(int), (char *)&step, (char *)&step);
  CmiFree(msg);
}

// Process 0: puts into process 1's handle.
static void putHandler(void *msg) {
  StepMsg *m = (StepMsg *)msg;
  int step = m->step;
  if (step == kSignalStep) {
    if (!CmiIsPutSignalCapable())
      CmiAbort("rdma_device_reg_cache: put with signal is Converse's message "
               "here, which does not use the remote region\n");
    NcpyOperationInfo *info = handle.createNcpyOpInfo(
        handle, m->dest, sizeof(int), (char *)&step, (char *)&step, -1,
        CMK_DIRECT_API, nullptr);
    CmiIssueRputSignal(info, 1, signalKind, (uint16_t)step);
  } else if (step == kRawStep) {
    CmiNcpyBuffer src = handle;
    src.cnt = kRawBytes;
    CmiRdmaPutRaw(src, m->dest, kRawDisp);
  } else {
    handle.rdmaPut(m->dest, sizeof(int), (char *)&step, (char *)&step);
  }
  CmiFree(msg);
}

// Runs on the thread that polled the completion, on the initiator: process 1
// for a get, process 0 for a put.
static void ncpyAckHandler(void *context) {
  NcpyOperationInfo *info = (NcpyOperationInfo *)context;
  int step;
  memcpy(&step, info->srcAck, sizeof(int));
  if (step == kSignalStep) return; // the signal in process 1 reports it
  StepMsg *m = (StepMsg *)CmiAlloc(sizeof(StepMsg));
  CmiSetHandler(m, landedIdx);
  m->step = step;
  CmiSyncSendAndFree(1, sizeof(StepMsg), m);
}

// Process 1, any thread: the put with signal landed.
static void signalHandler(void *, int destPe, uint16_t signal, int,
                          size_t size) {
  if (signal != kSignalStep)
    CmiAbort("rdma_device_reg_cache: signal %d of %zu bytes\n", signal, size);
  StepMsg *m = (StepMsg *)CmiAlloc(sizeof(StepMsg));
  m->step = signal;
  CmiSetHandler(m, landedIdx);
  CmiSyncSendAndFree(destPe, sizeof(StepMsg), m);
}

// Process 1: the raw put's bytes, until they are all there. The 10 s only
// turns a put that never lands into a failure; it orders nothing.
static void recheckHandler(void *msg) {
  int bad = -1;
  for (int i = 0; i < kAllocE && bad < 0; i++)
    if (bufE[i] != expectedAt(kRawStep, i)) bad = i;
  if (bad < 0)
    CmiSetHandler(msg, landedIdx);
  else if (CmiWallTimer() - rawSince > 10.0)
    CmiAbort("rdma_device_reg_cache: step %d: 10 s after the raw put, byte "
             "%d of the allocation is %d, expected %d\n", kRawStep, bad,
             bufE[bad], expectedAt(kRawStep, bad));
  CmiSyncSendAndFree(1, sizeof(StepMsg), msg);
}

// Process 1: the bytes are there.
static void landedHandler(void *msg) {
  StepMsg *m = (StepMsg *)msg;
  if (m->step >= 22) {
    for (int i = 0; i < kAllocE; i++)
      if (bufE[i] != expectedAt(m->step, i))
        CmiAbort("rdma_device_reg_cache: step %d: byte %d of the allocation "
                 "is %d, expected %d\n", m->step, i, bufE[i],
                 expectedAt(m->step, i));
  } else {
    for (int i = 0; i < kBytes; i++)
      if (landing[i] != pattern(m->step, i))
        CmiAbort("rdma_device_reg_cache: step %d: byte %d is %d, expected "
                 "%d\n", m->step, i, landing[i], pattern(m->step, i));
  }
  release(m->step);
  CmiSetHandler(m, nextIdx);
  CmiSyncSendAndFree(0, sizeof(StepMsg), m);
}

// Process 0: the get is done.
static void nextHandler(void *msg) {
  int step = ((StepMsg *)msg)->step;
  CmiFree(msg);
  release(step);
  if (step + 1 < kSteps) {
    startStep(step + 1);
    return;
  }
  CmiPrintf("rdma_device_reg_cache: %d transfers, at most %d registrations "
            "kept%s, %ld made in process 0 PASS\n", kSteps, kept,
            capped ? ", the large allocation per buffer" : "",
            CmiDeviceRegistrationsMade());
  CmiExit(0);
}

static void mymain(int argc, char **argv) {
  getIdx = CmiRegisterHandler(getHandler);
  putIdx = CmiRegisterHandler(putHandler);
  recheckIdx = CmiRegisterHandler(recheckHandler);
  landedIdx = CmiRegisterHandler(landedHandler);
  nextIdx = CmiRegisterHandler(nextHandler);
  if (CmiGetArgc(argv) < 2)
    CmiAbort("rdma_device_reg_cache: give the number of registrations kept\n");
  kept = atoi(argv[1]);
  capped = CmiGetArgc(argv) > 2 && (long)atoi(argv[2]) << 20 < kAllocE;
  if (capped && kept < 1024)
    CmiAbort("rdma_device_reg_cache: a whole-allocation limit with 1024 "
             "kept only\n");
  // Peers in one process would take the memcpy shortcut.
  if (CmiNumNodes() != 2 || CmiMyNodeSize() != 1)
    CmiAbort("rdma_device_reg_cache: needs 2 processes of 1 PE each\n");
  ops = CmiDeviceOpsMock();
  CmiRegionSetDeviceOps(ops);
  bufA = (char *)ops->allocDevice(kBytes, 0);
  CmiSetDirectNcpyAckHandler(ncpyAckHandler);
  if (CmiMyRank() == 0)
    signalKind = CmiRegisterRputSignalKind(signalHandler, nullptr);
  CmiBarrier();
  if (CmiMyPe() == 0) startStep(0);
}

int main(int argc, char **argv) {
  ConverseInit(argc, argv, (CmiStartFn)mymain, 0, 0);
  return 0;
}
