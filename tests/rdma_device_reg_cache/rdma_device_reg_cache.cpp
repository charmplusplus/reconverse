// The registrations of device buffers that CmiSetRdmaBufferInfo keeps
// (doc/internals/rdma.md), with the mock device operations: a buffer counts as
// device memory and has an allocation id, and is host memory to the network.
//
// Process 0 owns the sources and process 1 the destinations of a series of
// zero-copy gets. Both do the same with their own buffers at every step: make
// a handle, which registers the buffer, transfer, release the handle. Every
// step checks the bytes, the registrations made so far in each process
// (CmiDeviceRegistrationsMade) and that no handle is left
// (CmiRegisteredBuffers).
//
//   step 0-7    one buffer                              registered once
//   step 8      freed, allocated again at its address   registered again
//   step 9      the same, with step 8's handle released only after the new
//               one is made                             registered again
//   step 10-17  two buffers in turn                     each once, or at every
//                                                       step if one is kept
//   step 18     one of them while the other's handle is held
//
// Usage: <launcher> -n 2 ./rdma_device_reg_cache <kept> +pe 2
//        +nocopy_device_reg_cache <kept>, with 0, 1 or at least 2 kept
#include "conv-rdma.h"
#include "conv-region.h"
#include <converse.h>
#include <stdlib.h>
#include <string.h>

static const int kBytes = 65536;
static const int kSteps = 19;

struct StepMsg {
  char core[CmiMsgHeaderSizeBytes];
  int step;
  CmiNcpyBuffer src;
};

static int getIdx, landedIdx, nextIdx;
static int kept;

// This process's side; it has one PE.
static const CmiDeviceOps *ops;
static char *bufA, *bufB, *bufC;
static CmiNcpyBuffer handle, held;
static bool holding = false;

static char pattern(int step, int i) { return (char)((step * 29 + i) & 0xff); }

static CmiNcpyBuffer registered(char *p) {
  return CmiNcpyBuffer(p, kBytes, CMK_BUFFER_REG, CMK_BUFFER_NODEREG);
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

// The buffer of a step, with handle its registration.
static char *prepare(int step) {
  char *p = bufA;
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
  if (step == 18) {
    held = registered(bufB);
    holding = true;
    p = bufC;
  }
  handle = registered(p);
  if (step == 9) { // the freed buffer's last handle
    held.deregisterMem();
    holding = false;
  }
  return p;
}

static long expectedMade(int step) {
  if (kept == 0) return 0;
  if (step < 8) return 1;
  if (step < 10) return step - 6; // 2, 3
  if (kept >= 2) return step == 10 ? 4 : 5;
  return step < 18 ? step - 6 : 12; // step 18: the held one; the other's own
}

static void release(int step) {
  handle.deregisterMem();
  if (holding) held.deregisterMem();
  holding = false;
  if (CmiRegisteredBuffers() != 0)
    CmiAbort("rdma_device_reg_cache: process %d step %d: %ld handles are "
             "registered after their release\n", CmiMyNode(), step,
             CmiRegisteredBuffers());
  if (CmiDeviceRegistrationsMade() != expectedMade(step))
    CmiAbort("rdma_device_reg_cache: process %d step %d: %ld registrations of "
             "device buffers were kept, expected %ld\n", CmiMyNode(), step,
             CmiDeviceRegistrationsMade(), expectedMade(step));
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
