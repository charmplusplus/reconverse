// The registered scheduler's iteration, on every PE:
//   0 with nothing to do, an iteration calls a handler at most once. The poll
//     source's ready function counts the calls;
//   1 with the PE's own queue never empty, a node message of lower priority
//     runs within 64 iterations (the slot table's length);
//   2 the same with a message in the PE's thread queue before each of its own;
//   3 a poll source that removes itself in ready() does not make the PE idle
//     while its own queue holds a message.
#include "converse.h"
#include <atomic>

static const int ITERATIONS = 2000, NODE_MESSAGES = 20, MAX_WAIT = 64, REMOVALS = 200;

struct Message { CmiMessageHeader header; int prio; };

CpvStaticDeclare(int, ownHandler);
CpvStaticDeclare(int, nodeHandler);
CpvStaticDeclare(int, doneHandler);
CpvStaticDeclare(int, exitHandler);
CpvStaticDeclare(int, phase);
CpvStaticDeclare(int, iterations);
CpvStaticDeclare(int, readyCalls);
CpvStaticDeclare(int, donePes);
static std::atomic<int> nodeRan{0}; // node messages that ran in this process
CpvStaticDeclare(int, seenRan);
CpvStaticDeclare(int, waited);
CpvStaticDeclare(int, relayHandler);
CpvStaticDeclare(int, plainHandler);
CpvStaticDeclare(int, pending); // phase 3: the PE's own queue holds a message
CpvStaticDeclare(int, removals);

static Message *newMessage(int handler, int prio) {
  Message *m = (Message *)CmiAlloc(sizeof(Message));
  m->header.handlerId = handler;
  m->header.messageSize = sizeof(Message);
  m->prio = prio;
  return m;
}

static void enqueueOwn(Message *m) {
  CsdEnqueueGeneral(m, CQS_QUEUEING_IFIFO, 8 * sizeof(int), (unsigned int *)&m->prio);
}

static void enqueueNode() {
  Message *m = newMessage(CpvAccess(nodeHandler), 5);
  CsdNodeEnqueueGeneral(m, CQS_QUEUEING_IFIFO, 8 * sizeof(int), (unsigned int *)&m->prio);
}

static int ready(void *) { CpvAccess(readyCalls)++; return 0; }
static void run(void *) { CmiAbort("sched_slots: the source was never ready"); }

static int removeSource(void *) { CsdSetPollSource(nullptr, nullptr, nullptr); return 0; }

static void plain(void *msg) { CmiFree(msg); CpvAccess(pending) = 0; }

static void idle(void *) {
  if (CpvAccess(pending)) CmiAbort("sched_slots: idle with a message in the PE's own queue");
}

static void removeAgain() {
  if (CpvAccess(pending)) return;
  if (CpvAccess(removals)++ == REMOVALS) {
    CpvAccess(phase) = 4;
    CmiSyncSendAndFree(0, sizeof(Message), newMessage(CpvAccess(doneHandler), 0));
    return;
  }
  CsdSetPollSource(removeSource, run, nullptr);
  CpvAccess(pending) = 1;
  enqueueOwn(newMessage(CpvAccess(plainHandler), 0));
}

// raised at the top of every iteration
static void iteration(void *) {
  if (CpvAccess(phase) == 3) removeAgain();
  if (CpvAccess(phase) != 0) return;
  if (CpvAccess(iterations)++ == 0) { CpvAccess(readyCalls) = 0; return; }
  if (CpvAccess(iterations) <= ITERATIONS) return;
  const int calls = CpvAccess(readyCalls);
  if (calls == 0 || calls > ITERATIONS)
    CmiAbort("sched_slots: the source was polled %d times in %d iterations", calls, ITERATIONS);
  CpvAccess(phase) = 1;
  CsdSetPollSource(nullptr, nullptr, nullptr);
  enqueueOwn(newMessage(CpvAccess(ownHandler), 0));
  if (CmiMyRank() == 0) enqueueNode();
}

static void own(void *msg) {
  const int ran = nodeRan.load();
  if (ran != CpvAccess(seenRan)) {
    CpvAccess(seenRan) = ran;
    CpvAccess(waited) = 0;
  }
  if (ran >= NODE_MESSAGES) {
    // phase 2 only where one PE has to reach the message, as the bound below
    if (CpvAccess(phase) == 1 && CmiMyNodeSize() == 1) {
      CpvAccess(phase) = 2;
      nodeRan = CpvAccess(seenRan) = CpvAccess(waited) = 0;
      enqueueNode();
    } else {
      CmiFree(msg);
      CpvAccess(phase) = 3;
      return;
    }
  }
  // one PE of the process alone has to reach the message within the bound
  if (CmiMyNodeSize() == 1 && ++CpvAccess(waited) > MAX_WAIT)
    CmiAbort("sched_slots: a node message waited for more than %d own messages", MAX_WAIT);
  enqueueOwn((Message *)msg);
  if (CpvAccess(phase) == 2)
    // CmiPushPE: a self-send would go to the PE's own queue
    CmiPushPE(CmiMyRank(), newMessage(CpvAccess(relayHandler), 0));
}

static void relay(void *msg) { CmiFree(msg); }

static void node(void *msg) {
  CmiFree(msg);
  if (nodeRan.load() + 1 < NODE_MESSAGES) enqueueNode();
  nodeRan++;
}

static void done(void *msg) {
  CmiFree(msg);
  if (++CpvAccess(donePes) == CmiNumPes())
    CmiSyncBroadcastAllAndFree(sizeof(Message), newMessage(CpvAccess(exitHandler), 0));
}

static void quit(void *msg) {
  CmiFree(msg);
  if (CmiMyPe() == 0) CmiPrintf("sched_slots: passed\n");
  CsdExitScheduler();
}

static void start(int, char **) {
  CpvInitialize(int, ownHandler); CpvInitialize(int, nodeHandler);
  CpvInitialize(int, doneHandler); CpvInitialize(int, exitHandler);
  CpvInitialize(int, phase); CpvInitialize(int, iterations);
  CpvInitialize(int, readyCalls); CpvInitialize(int, donePes);
  CpvInitialize(int, seenRan); CpvInitialize(int, waited);
  CpvInitialize(int, relayHandler); CpvInitialize(int, plainHandler);
  CpvInitialize(int, pending); CpvInitialize(int, removals);
  CpvAccess(pending) = CpvAccess(removals) = 0;
  CpvAccess(relayHandler) = CmiRegisterHandler(relay);
  CpvAccess(plainHandler) = CmiRegisterHandler(plain);
  CpvAccess(phase) = CpvAccess(iterations) = CpvAccess(readyCalls) = 0;
  CpvAccess(donePes) = CpvAccess(seenRan) = CpvAccess(waited) = 0;
  CpvAccess(ownHandler) = CmiRegisterHandler(own);
  CpvAccess(nodeHandler) = CmiRegisterHandler(node);
  CpvAccess(doneHandler) = CmiRegisterHandler(done);
  CpvAccess(exitHandler) = CmiRegisterHandler(quit);
  if (!CsdSetPollSource(ready, run, nullptr)) CmiAbort("sched_slots: no poll source");
  CcdCallOnConditionKeep(CcdSCHEDLOOP, (CcdCondFn)iteration, nullptr);
  CcdCallOnConditionKeep(CcdPROCESSOR_BEGIN_IDLE, (CcdCondFn)idle, nullptr);
  CcdCallOnConditionKeep(CcdPROCESSOR_STILL_IDLE, (CcdCondFn)idle, nullptr);
}

int main(int argc, char **argv) {
  ConverseInit(argc, argv, start, 0, 0);
  return 0;
}
