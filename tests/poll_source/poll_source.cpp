// CsdAddPollSource: two sources, each a queue per PE that a thread outside
// Converse fills. Every PE runs ITEMS items of each source while it is idle, then
// ITEMS more of each while it always has a message of its own in its queue. An
// item must run on its PE, once and in order. The first argument says whether
// the scheduler in use polls sources ("polled") or not ("ignored").
#include "converse.h"
#include <atomic>
#include <deque>
#include <mutex>
#include <stdio.h>
#include <string.h>
#include <thread>

static const int ITEMS = 200, SOURCES = 2, MAXPES = 64;

struct Item { int rank, seq; };
struct ItemQueue {
  std::mutex lock;
  std::deque<Item> items;
  std::atomic<int> size{0};
  int ran = 0; // used by the PE only
};
static ItemQueue queues[SOURCES][MAXPES];
static std::atomic<bool> busy[MAXPES];
static std::atomic<int> calls{0};
static bool polled;

CpvStaticDeclare(int, spinHandler);
CpvStaticDeclare(int, doneHandler);
CpvStaticDeclare(int, exitHandler);
CpvStaticDeclare(int, donePes);

struct Message { CmiMessageHeader header; };

static Message *newMessage(int handler) {
  Message *m = (Message *)CmiAlloc(sizeof(Message));
  m->header.handlerId = handler;
  m->header.messageSize = sizeof(Message);
  return m;
}

static void fill(int rank) {
  for (int i = 0; i < ITEMS; i++)
    for (auto &source : queues) {
      ItemQueue &q = source[rank];
      std::lock_guard<std::mutex> g(q.lock);
      q.items.push_back({rank, i});
      q.size++;
    }
}

template <int S> int ready() {
  calls++;
  return queues[S][CmiMyRank()].size.load() > 0;
}

template <int S> void run() {
  ItemQueue &q = queues[S][CmiMyRank()];
  Item it;
  {
    std::lock_guard<std::mutex> g(q.lock);
    it = q.items.front();
    q.items.pop_front();
    q.size--;
  }
  if (it.rank != CmiMyRank()) CmiAbort("poll_source: an item ran on another PE");
  if (it.seq != q.ran % ITEMS) CmiAbort("poll_source: an item ran out of order");
  q.ran++;
  // the idle phase ends when both queues have run their first ITEMS
  if (q.ran == ITEMS && queues[1 - S][CmiMyRank()].ran >= ITEMS)
    CsdEnqueue(newMessage(CpvAccess(spinHandler)));
}

static void sendDone() {
  CmiSyncSendAndFree(0, sizeof(Message), newMessage(CpvAccess(doneHandler)));
}

// Keeps one message in the PE's queue until all items have run.
static void spin(void *msg) {
  const int r = CmiMyRank();
  busy[r] = true;
  if (queues[0][r].ran == 2 * ITEMS && queues[1][r].ran == 2 * ITEMS) {
    CmiFree(msg);
    sendDone();
  } else {
    CsdEnqueue(msg);
  }
}

static void done(void *msg) {
  CmiFree(msg);
  if (++CpvAccess(donePes) < CmiNumPes()) return;
  printf("poll_source: all PEs done\n");
  CmiSyncBroadcastAllAndFree(sizeof(Message), newMessage(CpvAccess(exitHandler)));
}

static void stop(void *msg) {
  CmiFree(msg);
  if (!polled && calls != 0) CmiAbort("poll_source: a source was polled");
  CsdExitScheduler();
}

static void start(int argc, char **argv) {
  CpvInitialize(int, spinHandler);
  CpvInitialize(int, doneHandler);
  CpvInitialize(int, exitHandler);
  CpvInitialize(int, donePes);
  CpvAccess(donePes) = 0;
  CpvAccess(spinHandler) = CmiRegisterHandler(spin);
  CpvAccess(doneHandler) = CmiRegisterHandler(done);
  CpvAccess(exitHandler) = CmiRegisterHandler(stop);
  if (CmiMyNodeSize() > MAXPES) CmiAbort("poll_source: too many PEs");
  if ((CsdPollSourcesActive() != 0) != polled)
    CmiAbort("poll_source: CsdPollSourcesActive is wrong");
  if (!polled) {
    sendDone();
    return;
  }
  if (CsdAddPollSource(ready<0>, run<0>, 1))
    CmiAbort("poll_source: a source was added after start-up");
  const int r = CmiMyRank();
  std::thread([r] {
    fill(r);
    while (!busy[r]) std::this_thread::yield();
    fill(r);
  }).detach();
}

int main(int argc, char **argv) {
  polled = argc > 1 && strcmp(argv[1], "polled") == 0;
  if (CsdAddPollSource(nullptr, run<0>, 1) || CsdAddPollSource(ready<0>, run<0>, 0)) {
    printf("poll_source: a wrong source was accepted\n");
    return 1;
  }
  if (!CsdAddPollSource(ready<0>, run<0>, 1) || !CsdAddPollSource(ready<1>, run<1>, 1)) {
    printf("poll_source: a source was refused\n");
    return 1;
  }
  ConverseInit(argc, argv, start);
  return 0;
}
