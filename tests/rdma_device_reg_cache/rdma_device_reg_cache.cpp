// The registrations of device buffers that CmiSetRdmaBufferInfo keeps
// (doc/internals/rdma.md), with the mock device operations: a buffer counts as
// device memory and has an allocation id, and is host memory to the network.
//
// Process 0 owns the sources and process 1 the destinations of a series of
// zero-copy gets. Both do the same with their own buffers at every step: make
// a handle, which registers the buffer, transfer, release the handle. Every
// step checks the bytes, the registrations made so far in each process
// (CmiDeviceRegistrationsMade), the ones it holds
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
//
// Usage: <launcher> -n 2 ./rdma_device_reg_cache <kept> +pe 2
//        +nocopy_device_reg_cache <kept>, with 0, 1 or at least 2 kept
#include "conv-rdma.h"
#include "conv-region.h"
#include <converse.h>
#include <stdlib.h>
#include <string.h>

static const int kBytes = 65536;
static const int kSteps = 22;

struct StepMsg {
  char core[CmiMsgHeaderSizeBytes];
  int step;
  CmiNcpyBuffer src;
};

static int getIdx, landedIdx, nextIdx;
static int kept;

// This process's side; it has one PE.
static const CmiDeviceOps *ops;
static char *bufA, *bufB, *bufC, *bufD, *bufF;
static CmiNcpyBuffer handle, held;
static bool holding = false;
static void *stepMr[kSteps], *heldMr, *prevHeldMr;

static char pattern(int step, int i) { return (char)((step * 29 + i) & 0xff); }

static CmiNcpyBuffer registered(char *p) {
  return CmiNcpyBuffer(p, kBytes, CMK_BUFFER_REG, CMK_BUFFER_NODEREG);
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
  if (kept >= 2) return step == 10 ? 4 : step < 19 ? 5 : step < 21 ? 6 : 7;
  if (step < 18) return step - 6;
  if (step == 21) return 14;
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
  handle = registered(p);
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
  for (int i = 0; i < kBytes; i++) p[i] = pattern(step, i);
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
  memset(landing, 0, kBytes);
  handle.rdmaGet(m->src, sizeof(int), (char *)&step, (char *)&step);
  CmiFree(msg);
}

// Runs on the thread that polled the completion.
static void ncpyAckHandler(void *context) {
  NcpyOperationInfo *info = (NcpyOperationInfo *)context;
  StepMsg *m = (StepMsg *)CmiAlloc(sizeof(StepMsg));
  CmiSetHandler(m, landedIdx);
  memcpy(&m->step, info->srcAck, sizeof(int));
  CmiSyncSendAndFree(1, sizeof(StepMsg), m);
}

// Process 1: the bytes are there.
static void landedHandler(void *msg) {
  StepMsg *m = (StepMsg *)msg;
  for (int i = 0; i < kBytes; i++)
    if (landing[i] != pattern(m->step, i))
      CmiAbort("rdma_device_reg_cache: step %d: byte %d is %d, expected %d\n",
               m->step, i, landing[i], pattern(m->step, i));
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
  CmiPrintf("rdma_device_reg_cache: %d gets, at most %d registrations kept, "
            "%ld made in process 0 PASS\n", kSteps, kept,
            CmiDeviceRegistrationsMade());
  CmiExit(0);
}

static void mymain(int argc, char **argv) {
  getIdx = CmiRegisterHandler(getHandler);
  landedIdx = CmiRegisterHandler(landedHandler);
  nextIdx = CmiRegisterHandler(nextHandler);
  if (CmiGetArgc(argv) < 2)
    CmiAbort("rdma_device_reg_cache: give the number of registrations kept\n");
  kept = atoi(argv[1]);
  // Peers in one process would take the memcpy shortcut.
  if (CmiNumNodes() != 2 || CmiMyNodeSize() != 1)
    CmiAbort("rdma_device_reg_cache: needs 2 processes of 1 PE each\n");
  ops = CmiDeviceOpsMock();
  CmiRegionSetDeviceOps(ops);
  bufA = (char *)ops->allocDevice(kBytes, 0);
  CmiSetDirectNcpyAckHandler(ncpyAckHandler);
  CmiBarrier();
  if (CmiMyPe() == 0) startStep(0);
}

int main(int argc, char **argv) {
  ConverseInit(argc, argv, (CmiStartFn)mymain, 0, 0);
  return 0;
}
