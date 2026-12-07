// Repeated bursts into PE 0's thread queue while PE 0 is busy, and its
// segment counts after each round (issue #271, reconverse #340 review):
//   remote: every other PE pushes `per` messages at PE 0 while PE 0 spins in
//           a handler (thread_queue_order's phase 1, repeated);
//   self:   PE 0 pushes `per` messages to its own thread queue from one
//           handler (phase 2, repeated); runs with +pe 1 too.
// Every message must arrive exactly once (per sender: count and seq sum; in
// order unless `ordered` is 0). After each round PE 0 prints the segments its
// queue has allocated and recycled (CmiThreadQueueSegmentCounts) and its
// resident set. Round 1 must cross a segment boundary and recycle a segment,
// and the segments one burst needed must serve the next identical burst: the
// count may not grow by more than 2 after round 2. Before the free list, the
// queue reused only a few drained segments while its consumer was busy and
// allocated the rest again in every round.
// Usage: thread_queue_growth +pe N [remote|self] [rounds] [per] [ordered 0|1]
#include "converse.h"
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#ifdef __linux__
#include <unistd.h>
#endif

struct Msg {
  char core[CmiMsgHeaderSizeBytes];
  int round;
  int sender;
  long seq;
};

static int msg_idx, push_idx, self_idx;
static bool selfMode = false, ordered = true;
static int rounds = 6;
static long per = 20000;
static int round_ = 0;
static long received = 0, expected = 0;
static std::vector<long> nextSeq, cnt;
static std::vector<long long> sum; // 64-bit where long is not (Windows)
static std::vector<long> segAfter;
static long segStart = 0;
static bool segmented = false;
static std::atomic<int> producersDone{0};

// resident set in KB, for the log (0 where /proc is missing)
static long rssKB() {
#ifdef __linux__
  long pages = 0, res = 0;
  FILE *f = fopen("/proc/self/statm", "r");
  if (f) {
    if (fscanf(f, "%ld %ld", &pages, &res) != 2) res = 0;
    fclose(f);
  }
  return res * (sysconf(_SC_PAGESIZE) / 1024);
#else
  return 0;
#endif
}

static void sendOne(int r, long seq) {
  Msg *m = (Msg *)CmiAlloc(sizeof(Msg));
  m->round = r;
  m->sender = CmiMyPe();
  m->seq = seq;
  CmiSetHandler(m, msg_idx);
  if (CmiMyPe() == 0)
    CmiPushPE(0, m); // the thread queue; a self CmiSyncSend would not use it
  else
    CmiSyncSendAndFree(0, sizeof(Msg), m);
}

static void startRound(int r);

static void finishRound() {
  int n = CmiMyNodeSize();
  int first = selfMode ? 0 : 1, last = selfMode ? 0 : n - 1;
  for (int s = first; s <= last; s++)
    if (cnt[s] != per || sum[s] != (long long)per * (per - 1) / 2)
      CmiAbort("thread_queue_growth: FAIL round %d sender %d: %ld messages, seq sum %lld\n",
               round_ + 1, s, cnt[s], sum[s]);
  long segs = 0, recycled = 0;
  CmiThreadQueueSegmentCounts(0, &segs, &recycled);
  segAfter.push_back(segs);
  CmiPrintf("thread_queue_growth: round %d passed, %ld messages; segments allocated %ld, "
            "recycled %ld, rss %ld KB\n", round_ + 1, received, segs, recycled, rssKB());
  if (segmented && round_ == 0 && recycled == 0)
    CmiAbort("thread_queue_growth: FAIL: round 1 recycled no segment, so it crossed no "
             "segment boundary; raise per\n");
  if (round_ + 1 < rounds) {
    startRound(round_ + 1);
    return;
  }
  if (segmented) {
    long growth = segAfter.back() - segAfter[segAfter.size() > 1 ? 1 : 0];
    if (growth > 2)
      CmiAbort("thread_queue_growth: FAIL: %ld more segments allocated over rounds 3-%d, "
               "which repeated round 2's burst\n", growth, rounds);
  }
  CmiPrintf("thread_queue_growth: PASS\n");
  CmiExit(0);
}

static void msgHandler(void *vm) {
  Msg *m = (Msg *)vm;
  if (m->round != round_)
    CmiAbort("thread_queue_growth: FAIL: message from round %d in round %d\n", m->round + 1,
             round_ + 1);
  if (ordered && m->seq != nextSeq[m->sender])
    CmiAbort("thread_queue_growth: FAIL: sender %d seq %ld, expected %ld\n", m->sender, m->seq,
             nextSeq[m->sender]);
  nextSeq[m->sender] = m->seq + 1;
  cnt[m->sender]++;
  sum[m->sender] += m->seq;
  CmiFree(m);
  if (++received == expected) finishRound();
}

// other PEs, remote mode
static void pushHandler(void *vm) {
  int r = ((Msg *)vm)->round;
  CmiFree(vm);
  for (long i = 0; i < per; i++) sendOne(r, i);
  producersDone.fetch_add(1, std::memory_order_release);
}

// PE 0, self mode: everything is pushed before any of it can be taken
static void selfHandler(void *vm) {
  int r = ((Msg *)vm)->round;
  CmiFree(vm);
  for (long i = 0; i < per; i++) sendOne(r, i);
}

static void startRound(int r) {
  round_ = r;
  received = 0;
  int n = CmiMyNodeSize();
  for (int s = 0; s < n; s++) {
    nextSeq[s] = cnt[s] = 0;
    sum[s] = 0;
  }
  if (selfMode) {
    expected = per;
    Msg *m = (Msg *)CmiAlloc(sizeof(Msg));
    m->round = r;
    CmiSetHandler(m, self_idx);
    CmiPushPE(0, m);
  } else {
    expected = (long)(n - 1) * per;
    for (int pe = 1; pe < n; pe++) {
      Msg *m = (Msg *)CmiAlloc(sizeof(Msg));
      m->round = r;
      CmiSetHandler(m, push_idx);
      CmiSyncSendAndFree(pe, sizeof(Msg), m);
    }
    // busy: take nothing until every producer has pushed its burst
    while (producersDone.load(std::memory_order_acquire) < (r + 1) * (n - 1)) {
    }
  }
}

static void moduleInit(int argc, char **argv) {
  argc = CmiGetArgc(argv);
  msg_idx = CmiRegisterHandler(msgHandler);
  push_idx = CmiRegisterHandler(pushHandler);
  self_idx = CmiRegisterHandler(selfHandler);
  if (argc > 1) selfMode = strcmp(argv[1], "self") == 0;
  if (argc > 2) rounds = atoi(argv[2]);
  if (argc > 3) per = atol(argv[3]);
  if (argc > 4) ordered = atoi(argv[4]) != 0;
  if (CmiNumNodes() != 1 || (!selfMode && CmiMyNodeSize() < 2) || rounds < 1) {
    if (CmiMyPe() == 0)
      CmiPrintf("thread_queue_growth: needs one process, with at least 2 PEs in remote mode\n");
    CmiExit(1);
    return;
  }
  // every PE registers its handlers before PE 0 starts anyone
  CmiNodeAllBarrier();
  if (CmiMyPe() == 0) {
    int n = CmiMyNodeSize();
    nextSeq.assign(n, 0);
    cnt.assign(n, 0);
    sum.assign(n, 0);
    long recycled = 0;
    segmented = CmiThreadQueueSegmentCounts(0, &segStart, &recycled) != 0;
    CmiPrintf("thread_queue_growth: %s mode, %d PEs, %d rounds of %ld per sender; %s\n",
              selfMode ? "self" : "remote", n, rounds, per,
              segmented ? "segmented queue" : "not the segmented queue: delivery checks only");
    startRound(0);
  }
}

int main(int argc, char **argv) {
  ConverseInit(argc, argv, moduleInit, 0, 0);
  return 0;
}
