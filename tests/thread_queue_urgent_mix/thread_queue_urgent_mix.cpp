// Urgent and ordinary messages to one PE, mixed, with enough urgent ones that
// the urgent queue links segment after segment (reconverse #340 review). Every
// message carries its sender, whether it is urgent, and a sequence number per
// sender and kind; PE 0 checks that each sender's urgent and ordinary messages
// arrive complete and each in order, in three phases:
//   1. burst:  PE 0 blocks in a handler while every other PE of its process
//              sends it `per` urgent messages (CmiSyncSendAndFreeUrgent) and
//              `per` ordinary ones, alternating;
//   2. self:   PE 0 pushes `per` of each to itself from one handler,
//              alternating CmiPushPEUrgent and CmiPushPE;
//   3. stream: the other PEs send as in phase 1 while PE 0 takes them.
// In phases 1 and 2 everything is queued before PE 0 takes any of it, so
// every urgent message must run before the first ordinary one. At the end,
// with the segmented queue, PE 0's urgent queue must have drained and recycled
// a segment (CmiThreadQueueSegmentCounts), so the test did cross a boundary.
// Single process only (the phase 1 hand-off is a process-local counter).
//
// Usage: thread_queue_urgent_mix +pe N [per]
#include "converse.h"
#include <atomic>
#include <stdio.h>
#include <stdlib.h>
#include <vector>

struct Msg {
  char core[CmiMsgHeaderSizeBytes];
  int phase;
  int sender;
  int urgent;
  long seq;
};

static int msg_idx, burst_idx, stream_idx, self_idx;
static long per = 3000; // per sender and kind
static std::atomic<int> producers_done{0};
static std::vector<long> next_seq[2]; // PE 0: next expected seq per sender, by kind
static long received = 0, expected = 0;
static long ordinarySeen = 0; // ordinary messages taken in this phase
static int phase = 0;

static void sendPair(int ph, long seq) {
  for (int urgent = 1; urgent >= 0; urgent--) {
    Msg *m = (Msg *)CmiAlloc(sizeof(Msg));
    m->phase = ph;
    m->sender = CmiMyPe();
    m->urgent = urgent;
    m->seq = seq;
    CmiSetHandler(m, msg_idx);
    if (CmiMyPe() == 0) { // phase 2
      if (urgent) CmiPushPEUrgent(0, m);
      else CmiPushPE(0, m);
    } else if (urgent) {
      CmiSyncSendAndFreeUrgent(0, sizeof(Msg), m);
    } else {
      CmiSyncSendAndFree(0, sizeof(Msg), m);
    }
  }
}

static void fail(const char *what, const Msg *m) {
  CmiPrintf("thread_queue_urgent_mix: FAIL in phase %d: %s (sender %d, %s, seq %ld, "
            "expected %ld)\n", phase + 1, what, m->sender, m->urgent ? "urgent" : "ordinary",
            m->seq, next_seq[m->urgent][m->sender]);
  CmiAbort("thread_queue_urgent_mix");
}

static void startPhase(int ph);

static void msgHandler(void *vm) {
  Msg *m = (Msg *)vm;
  if (m->phase != phase) fail("message from another phase", m);
  if (m->seq != next_seq[m->urgent][m->sender]) fail("out of order or lost", m);
  if (m->urgent && ordinarySeen > 0 && phase < 2)
    fail("urgent message ran after an ordinary one queued with it", m);
  if (!m->urgent) ordinarySeen++;
  next_seq[m->urgent][m->sender]++;
  CmiFree(m);
  if (++received < expected) return;
  CmiPrintf("thread_queue_urgent_mix: phase %d passed (%ld messages)\n", phase + 1, received);
  if (phase < 2) {
    startPhase(phase + 1);
    return;
  }
  long segs = 0, recycled = 0;
  if (CmiThreadQueueSegmentCounts(1, &segs, &recycled)) {
    CmiPrintf("thread_queue_urgent_mix: urgent queue segments allocated %ld, recycled %ld\n",
              segs, recycled);
    if (recycled == 0) {
      CmiPrintf("thread_queue_urgent_mix: FAIL: the urgent queue recycled no segment, so it "
                "crossed no segment boundary; raise per\n");
      CmiAbort("thread_queue_urgent_mix");
    }
  }
  CmiPrintf("thread_queue_urgent_mix: PASS\n");
  CmiExit(0);
}

// other PEs, phase 1: send the burst, then tell PE 0
static void burstHandler(void *msg) {
  CmiFree(msg);
  for (long i = 0; i < per; i++) sendPair(0, i);
  producers_done.fetch_add(1, std::memory_order_release);
}

// other PEs, phase 3
static void streamHandler(void *msg) {
  CmiFree(msg);
  for (long i = 0; i < per; i++) sendPair(2, i);
}

// PE 0, phase 2: everything is pushed before any of it can be taken
static void selfHandler(void *msg) {
  CmiFree(msg);
  for (long i = 0; i < per; i++) sendPair(1, i);
}

static void signalOthers(int handler) {
  for (int pe = 1; pe < CmiMyNodeSize(); pe++) {
    Msg *m = (Msg *)CmiAlloc(sizeof(Msg));
    CmiSetHandler(m, handler);
    CmiSyncSendAndFree(pe, sizeof(Msg), m);
  }
}

static void startPhase(int ph) {
  phase = ph;
  received = 0;
  ordinarySeen = 0;
  for (int k = 0; k < 2; k++)
    for (long &s : next_seq[k]) s = 0;
  int others = CmiMyNodeSize() - 1;
  if (ph == 0) {
    expected = 2 * others * per;
    signalOthers(burst_idx);
    // take nothing until every burst is in the queues
    while (producers_done.load(std::memory_order_acquire) < others) {
    }
  } else if (ph == 1) {
    expected = 2 * per;
    Msg *m = (Msg *)CmiAlloc(sizeof(Msg));
    CmiSetHandler(m, self_idx);
    CmiPushPE(CmiMyRank(), m);
  } else {
    expected = 2 * others * per;
    signalOthers(stream_idx);
  }
}

static void moduleInit(int argc, char **argv) {
  argc = CmiGetArgc(argv);
  msg_idx = CmiRegisterHandler(msgHandler);
  burst_idx = CmiRegisterHandler(burstHandler);
  stream_idx = CmiRegisterHandler(streamHandler);
  self_idx = CmiRegisterHandler(selfHandler);
  if (argc > 1) per = atol(argv[1]);
  if (CmiNumNodes() != 1 || CmiMyNodeSize() < 2) {
    if (CmiMyPe() == 0)
      CmiPrintf("thread_queue_urgent_mix: needs one process with at least 2 PEs\n");
    CmiExit(1);
    return;
  }
  // every PE registers its handlers before PE 0 starts anyone
  CmiNodeAllBarrier();
  if (CmiMyPe() == 0) {
    next_seq[0].assign(CmiMyNodeSize(), 0);
    next_seq[1].assign(CmiMyNodeSize(), 0);
    startPhase(0);
  }
}

int main(int argc, char **argv) {
  ConverseInit(argc, argv, moduleInit, 0, 0);
  return 0;
}
