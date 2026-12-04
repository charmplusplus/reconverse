/* A Converse program written in C: compiled by the C compiler, it checks that
   the C-callable API in converse.h links from C (reconverse issue #284). */
#include "converse.h"
#include "conv-region.h"

typedef struct {
  CmiMessageHeader header;
  int hops;
} RingMsg;

static int ringHandler;
static CmiNodeLock countLock;
static int handled = 0; /* messages handled in this process, under countLock */

static void sendRing(int dest, int hops) {
  RingMsg *msg = (RingMsg *)CmiAlloc(sizeof(RingMsg));
  CmiSetHandler(msg, ringHandler);
  msg->hops = hops;
  CmiSyncSendAndFree(dest, sizeof(RingMsg), msg);
}

static void ringHandlerFn(void *vmsg) {
  RingMsg *msg = (RingMsg *)vmsg;
  int hops = msg->hops;
  CmiFree(msg);

  CmiLock(countLock);
  handled++;
  CmiUnlock(countLock);

  if (hops == CmiNumPes()) {
    /* The message has gone once round every PE and is back on PE 0. */
    CmiLock(countLock);
    CmiPrintf("c_program: ring of %d PEs complete (%d handled here)\n",
              CmiNumPes(), handled);
    CmiUnlock(countLock);
    CmiExit(0);
    return;
  }
  sendRing((CmiMyPe() + 1) % CmiNumPes(), hops + 1);
}

/* Fills a stretch of this PE's stack with a byte that is not zero, so that
   the frames of the next calls start out holding it rather than zeros. */
static void dirtyStack(void) {
  volatile unsigned char junk[16384];
  size_t i;
  for (i = 0; i < sizeof(junk); i++) junk[i] = 0xab;
}

/* The fields a host target leaves unused must be zero: they are reserved
   for device regions, and a later version may read them. */
static void checkUnused(const CmiTarget *t, const char *which) {
  int i;
  for (i = 0; i < CMI_TARGET_DEVHANDLE_BYTES; i++)
    if (t->devHandle[i] != 0)
      CmiAbort("c_program: %s: devHandle[%d] is %d, not 0\n", which, i,
               t->devHandle[i]);
  for (i = 0; i < CMI_TARGET_RESERVED_BYTES; i++)
    if (t->reserved[i] != 0)
      CmiAbort("c_program: %s: reserved[%d] is %d, not 0\n", which, i,
               t->reserved[i]);
  if (t->devOffset != 0)
    CmiAbort("c_program: %s: devOffset is %llu, not 0\n", which,
             (unsigned long long)t->devOffset);
}

static void makeAndCheck(CmiRegion r, CmiCounter c, const char *which) {
  CmiTarget t = CmiTargetMake(r, CMI_PIECE_ALL, c);
  checkUnused(&t, which);
}

/* Regions and counters (conv-region.h) link from C too, and a target has
   the size and layout that C++ code gives it (the header's static asserts
   run in this C11 compile as well). */
static void regionCheck(void) {
  static unsigned char mem[64];
  unsigned char src[8] = {1, 2, 3, 4, 5, 6, 7, 8};
  CmiCounter c = CmiCounterCreate(2, CmiCounterActionNone(), 0);
  CmiRegion r = CmiRegionCreate(mem, sizeof(mem), CMI_MEM_HOST, 0, 0);
  CmiTarget t = CmiTargetMake(NULL, CMI_PIECE_ALL, c);
  CmiTarget tr = CmiTargetMake(r, CMI_PIECE_ALL, c);
  CmiAttachment a = CmiAttachTarget(&t), ar = CmiAttachTarget(&tr);
  if (sizeof(CmiTarget) != 256)
    CmiAbort("c_program: CmiTarget is %d bytes, not 256\n",
             (int)sizeof(CmiTarget));
  dirtyStack();
  makeAndCheck(NULL, c, "a counter-only target");
  dirtyStack();
  makeAndCheck(r, c, "a target with a region and a counter");
  dirtyStack();
  makeAndCheck(r, NULL, "a target with a region only");
  if (CmiSignal(a) != CMI_REGION_OK || CmiCounterValue(c) != 1)
    CmiAbort("c_program: a signal left the counter at %d, not 1\n",
             (int)CmiCounterValue(c));
  if (CmiPut(ar, 8, src, sizeof(src), NULL, NULL, NULL) != CMI_REGION_OK ||
      CmiCounterValue(c) != 0 || mem[8] != 1 || mem[15] != 8)
    CmiAbort("c_program: a put left the counter at %d\n",
             (int)CmiCounterValue(c));
  CmiDetachTarget(a, NULL, NULL);
  CmiDetachTarget(ar, NULL, NULL);
  CmiRegionDestroy(r, 0, NULL, NULL);
  CmiCounterDestroy(c, 0, NULL, NULL);
}

/* The calls for a runtime that carries contributions itself link from C. */
static void runtimeCheck(void) {
  static unsigned char mem[64];
  CmiCounter c = CmiCounterCreate(3, CmiCounterActionNone(), 0);
  CmiRegion r = CmiRegionCreate(mem, sizeof(mem), CMI_MEM_HOST, 0, 0);
  CmiCounterContribute(c, 2);
  if (CmiCounterValue(c) != 1 || CmiCounterLanded(c) != 2 ||
      CmiRegionLandedUncounted(r) != 0)
    CmiAbort("c_program: after a contribution of 2: value %d, landed %lld, "
             "landed without a counter %llu\n", (int)CmiCounterValue(c),
             (long long)CmiCounterLanded(c),
             (unsigned long long)CmiRegionLandedUncounted(r));
  {
    /* the counter continues from its state, with a new index */
    CmiCounterState st;
    CmiCounter m;
    if (CmiCounterActionPending(c) != 0)
      CmiAbort("c_program: a counter with no action has an action pending\n");
    CmiCounterMove(c, &st);
    m = CmiCounterCreateFrom(&st, CmiCounterActionNone(), 0);
    if (CmiCounterValue(m) != 1 || CmiCounterLanded(m) != 0)
      CmiAbort("c_program: after the migration: value %d, landed %lld\n",
               (int)CmiCounterValue(m), (long long)CmiCounterLanded(m));
    c = m;
  }
  {
    CmiTarget t = CmiTargetMake(r, CMI_PIECE_ALL, NULL);
    CmiAttachment a = CmiAttachTarget(&t);
    if (CmiAttachmentInFlight(a) != 0)
      CmiAbort("c_program: a new attachment has transfers in flight\n");
    CmiDetachTarget(a, NULL, NULL);
  }
  /* teardown */
  CmiRegionDestroy(r, 0, NULL, NULL);
  CmiCounterDestroy(c, 0, NULL, NULL);
}

static void start(int argc, char **argv) {
  (void)argc;
  (void)argv;
  ringHandler = CmiRegisterHandler(ringHandlerFn);
  if (CmiMyRank() == 0)
    countLock = CmiCreateLock();
  CmiNodeBarrier();
  if (CmiMyPe() == 0) {
    regionCheck();
    runtimeCheck();
    sendRing(CmiNumPes() > 1 ? 1 : 0, 1);
  }
}

int main(int argc, char **argv) {
  ConverseInit(argc, argv, start, 0, 0);
  return 0;
}
