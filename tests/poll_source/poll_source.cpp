// CsdSetPollSource: a queue per PE that a thread outside Converse fills. Every
// PE runs its items in four phases of ITEMS items:
//   0 the PE is idle;
//   1 the PE's own queue always has a message (it enqueues itself), and a ready
//     source waits for at most MAX_WAIT of them and takes turns with them,
//     also when each of them polls the scheduler;
//   2 the node queue always has a message;
//   3 the source is replaced by one with another argument.
// Then the source is removed and a last batch must not run. The first program
// argument says whether the scheduler in use polls sources ("polled") or not;
// with "start" the start function itself runs the scheduler, with a ready
// source, and nothing else is tested.
#include "converse.h"
#include <atomic>
#include <mutex>
#include <deque>
#include <stdio.h>
#include <string.h>
#include <thread>

static const int ITEMS = 200, PHASES = 4, MAXPES = 64;
static const int MAX_WAIT = 4; // the slot table gives 1 or 2

struct Source {
  std::mutex lock;
  std::deque<int> items;
  std::atomic<int> size{0};
  int rank, arg;
};
static Source sources[2][MAXPES]; // [1]: the replacement

// A PE's own state
struct State {
  std::atomic<int> phase{0}; // other PEs read it in nodeSpin
  int ran = 0;
  bool idle = false;
  int waited = 0; // spin messages since the source became ready
  bool spun = false; // a spin message ran since the last item
  bool nested = false; // in pollNested
};
static State states[MAXPES];
static std::atomic<int> wanted[MAXPES]; // batches the PE has asked for
static bool polled, inStart;

CpvStaticDeclare(int, spinHandler);
CpvStaticDeclare(int, nodeSpinHandler);
CpvStaticDeclare(int, doneHandler);
CpvStaticDeclare(int, exitHandler);
CpvStaticDeclare(int, lastHandler);
CpvStaticDeclare(int, donePes);

struct Message { CmiMessageHeader header; int rank; int left; };

static Message *newMessage(int handler) {
  Message *m = (Message *)CmiAlloc(sizeof(Message));
  m->header.handlerId = handler;
  m->header.messageSize = sizeof(Message);
  m->rank = CmiMyRank();
  m->left = 0;
  return m;
}

// Only the PE's outermost scheduler loop may run items: neither a poll before
// that loop starts nor one inside a handler or run().
static void pollNested() {
  State &st = states[CmiMyRank()];
  st.nested = true;
  CsdSchedulePoll();
  st.nested = false;
}

// Suspends the PE's main thread: a stand-in thread runs a scheduler loop until
// this one is resumed, and never finishes that loop.
static void suspendMain() {
  State &st = states[CmiMyRank()];
  st.nested = true;
  CthYield();
  st.nested = false;
}

static int ready(void *arg) { return ((Source *)arg)->size.load() > 0; }

static void run(void *arg);

static void sendDone() {
  CmiSyncSendAndFree(0, sizeof(Message), newMessage(CpvAccess(doneHandler)));
}

static void startPhase(int r) {
  State &st = states[r];
  if (st.phase == 1) CsdEnqueue(newMessage(CpvAccess(spinHandler)));
  if (st.phase == 2)
    CmiSyncNodeSendAndFree(CmiMyNode(), sizeof(Message), newMessage(CpvAccess(nodeSpinHandler)));
  if (st.phase == 3 && !CsdSetPollSource(ready, run, &sources[1][r]))
    CmiAbort("poll_source: the second source was refused");
  if (st.phase == PHASES) {
    CsdSetPollSource(nullptr, nullptr, nullptr);
    CsdEnqueue(newMessage(CpvAccess(spinHandler)));
  }
  wanted[r]++;
}

static void run(void *arg) {
  Source &s = *(Source *)arg;
  const int r = CmiMyRank();
  State &st = states[r];
  int item;
  {
    std::lock_guard<std::mutex> g(s.lock);
    item = s.items.front();
    s.items.pop_front();
    s.size--;
  }
  if (st.nested) CmiAbort("poll_source: an item ran in a nested scheduler loop");
  if (s.rank != r) CmiAbort("poll_source: an item ran on another PE");
  if (s.arg != (st.phase == 3)) CmiAbort("poll_source: wrong argument");
  if (item != st.ran) CmiAbort("poll_source: an item ran out of order");
  if (st.idle) CmiAbort("poll_source: the PE is still marked idle");
  if (st.phase == 1 && !st.spun) CmiAbort("poll_source: two items ran before the PE's own message");
  st.spun = false;
  st.waited = 0;
  if (st.phase == 0) pollNested();
  if (st.phase == 0 && st.ran % 50 == 0) suspendMain();
  if (++st.ran < ITEMS) return;
  st.ran = 0;
  st.phase++;
  startPhase(r);
}

// Phase 1: keeps one message in the PE's queue. After the last phase: 1000
// turns in which the removed source must not run.
static void spin(void *vmsg) {
  Message *m = (Message *)vmsg;
  const int r = CmiMyRank();
  State &st = states[r];
  st.spun = true;
  if (st.phase == 1) {
    if (sources[0][r].size.load() == 0) st.waited = 0;
    else if (++st.waited > MAX_WAIT) CmiAbort("poll_source: a ready source waited too long");
    else
      // m is not queued now, so a poll returns. 1 to 20 of them: the outer
      // loop's turns do not depend on what a handler polls.
      for (int k = 0; k <= st.ran / 10; k++) pollNested();
    if (sources[0][r].size.load() % 50 == 1) suspendMain();
  } else if (st.phase < PHASES || (sources[1][r].size.load() == ITEMS && ++m->left > 1000)) {
    const bool last = st.phase == PHASES;
    CmiFree(m);
    if (last) sendDone();
    return;
  }
  CsdEnqueue(m);
}

// Phase 2: one message per PE stays in the node queue while any PE of the
// process is in the phase; any PE may run it.
static void nodeSpin(void *vmsg) {
  Message *m = (Message *)vmsg;
  if (states[m->rank].phase == 2 || m->left++ < 100)
    CmiSyncNodeSendAndFree(CmiMyNode(), sizeof(Message), m);
  else
    CmiFree(m);
}

static void done(void *msg) {
  CmiFree(msg);
  if (++CpvAccess(donePes) < CmiNumPes()) return;
  printf("poll_source: all PEs done\n");
  CmiSyncBroadcastAllAndFree(sizeof(Message),
      newMessage(polled ? CpvAccess(lastHandler) : CpvAccess(exitHandler)));
}

static void stop(void *msg) {
  CmiFree(msg);
  CsdExitScheduler();
}

// CsdScheduler(-1) with a ready source, from a handler or the start function,
// as an exit call makes it. It ends the PE's scheduler, so it comes last.
static void nestedForever() {
  const int r = CmiMyRank();
  Source &s = sources[1][r];
  while (s.size.load() == 0) { s.items.push_back(0); s.size++; }
  CsdSetPollSource(ready, run, &s);
  states[r].nested = true;
  CsdEnqueue(newMessage(CpvAccess(exitHandler)));
  CsdScheduler(-1);
}

static void lastNested(void *msg) {
  CmiFree(msg);
  nestedForever();
}

static void beginIdle(void *) { states[CmiMyRank()].idle = true; }
static void endIdle(void *) { states[CmiMyRank()].idle = false; }

static void start(int argc, char **argv) {
  CpvInitialize(int, spinHandler);
  CpvInitialize(int, nodeSpinHandler);
  CpvInitialize(int, doneHandler);
  CpvInitialize(int, exitHandler);
  CpvInitialize(int, lastHandler);
  CpvInitialize(int, donePes);
  CpvAccess(donePes) = 0;
  CpvAccess(spinHandler) = CmiRegisterHandler(spin);
  CpvAccess(nodeSpinHandler) = CmiRegisterHandler(nodeSpin);
  CpvAccess(doneHandler) = CmiRegisterHandler(done);
  CpvAccess(exitHandler) = CmiRegisterHandler(stop);
  CpvAccess(lastHandler) = CmiRegisterHandler(lastNested);
  const int r = CmiMyRank();
  if (r >= MAXPES) CmiAbort("poll_source: too many PEs");
  CcdCallOnConditionKeep(CcdPROCESSOR_BEGIN_IDLE, beginIdle, nullptr);
  CcdCallOnConditionKeep(CcdPROCESSOR_END_IDLE, endIdle, nullptr);
  for (int k = 0; k < 2; k++) {
    sources[k][r].rank = r;
    sources[k][r].arg = k;
  }
  if (inStart) {
    nestedForever();
    printf("poll_source: PE %d done\n", CmiMyPe());
    return;
  }
  if ((CsdSetPollSource(ready, run, &sources[0][r]) != 0) != polled)
    CmiAbort("poll_source: CsdSetPollSource returned the wrong answer");
  if (!polled) {
    sendDone();
    return;
  }
  startPhase(r);
  std::thread([r] {
    for (int batch = 0; batch <= PHASES; batch++) {
      while (wanted[r].load() <= batch) std::this_thread::yield();
      Source &s = sources[batch >= 3][r];
      for (int i = 0; i < ITEMS; i++) {
        std::lock_guard<std::mutex> g(s.lock);
        s.items.push_back(i);
        s.size++;
      }
    }
  }).detach();
  while (sources[0][r].size.load() == 0) std::this_thread::yield();
  pollNested();
}

int main(int argc, char **argv) {
  polled = argc > 1 && strcmp(argv[1], "polled") == 0;
  inStart = argc > 1 && strcmp(argv[1], "start") == 0;
  ConverseInit(argc, argv, start);
  return 0;
}
