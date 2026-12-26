// Registration-based scheduler: the default.
//
// Each pollable queue exposes a handler returning whether it did any work.
// Handlers are spread across a fixed slot table (scheduler_registry.cpp)
// according to a relative frequency. The table picks the handler that an
// iteration calls first; if it finds nothing, each of them is called once.
// Adding a queue means registering a handler here rather than editing the loop.
//
// Three ordering rules sit outside the table. Before everything, the urgent
// queue (CmiSyncSendAndFreeUrgent) gives up
// one message per iteration. Then the converse thread queue
// is drained before the sweep. It holds every other message delivered to
// this PE, including the ones Charm++'s _skipCldHandler still has to move
// into the prioritized CsdSchedQueue. Running CsdSchedQueue while it is
// non-empty picks the "highest priority" message from an incomplete set
// (issue #258). The thread queue can look empty while it is not: while a
// producer is descheduled between taking its slot and storing its message,
// the messages pushed after it are hidden (ThreadQueue in queue.h). So the
// drain can end, and a lower-priority local message run, with messages
// queued, for up to a time slice when threads outnumber cores; and
// CsdSchedulePoll can return, and idle be raised, with messages queued. A
// caller that waits for a message has to poll until it sees it.
//
// Second, node-level work comes before the PE's own queued work (issue
// #268). The node queue holds work that any PE of the process may run, put
// there so that whichever PE is free does it soonest. In the slot table, at
// weight 1 against 16, it waited behind up to 16 local messages per sweep on
// every PE, so on a process whose PEs all had local work a node request
// waited for many work items instead of one. Classic Converse also took
// incoming node messages ahead of all local Charm++ work. So after the thread
// queue, each iteration takes a message from the node queue, or from the
// node priority queue if its priority is at least as high as the PE's own
// next message. After +node_queue_max node messages in a row (default 16),
// one iteration skips this step if the PE has local work, so a stream of
// node messages cannot starve it. The node priority queue keeps a slot in
// the table for messages of lower priority than the local work.
//
// The original hardcoded loop is in scheduler_old.cpp (+old-scheduler), and
// the randomized loop in scheduler_randomized.cpp (+randomized_msgq).

#include "scheduler_take.h"
#include <algorithm>

extern std::vector<QueuePollHandler> g_handlers; //list of handlers
extern Groups g_groups; //groups of handlers by index
CpvExtern(QueuePollHandlerFn *, poll_handlers);
CpvExtern(std::vector<QueuePollHandlerFn> *, poll_each);

// Each handler is the source's take (scheduler_take.h) followed by running
// the message.
static inline bool runTaken(void *msg) {
  if (msg == nullptr) return false;
  CmiSchedulerReleaseIdle();
  CmiHandleMessage(msg);
  return true;
}

//poll the urgent queue (see top)
bool pollUrgentQueue() { return runTaken(CmiTakeUrgentQueue()); }

//poll converse-level thread queue
bool pollConverseThreadQueue() { return runTaken(CmiTakeThreadQueue()); }

//poll node priority queue
bool pollNodePrioQueue() { return runTaken(CmiTakeNodePrioQueue()); }

// the source ran since the PE's own queue was last polled
static thread_local bool t_sourceRan = false;

//poll thread priority queue
bool pollThreadPrioQueue() {
  t_sourceRan = false;
  return runTaken(CmiTakeThreadPrioQueue());
}

// node-level work before the PE's own (see top); runs ahead of the slot table
// node messages taken in a row, per PE
static thread_local int t_nodeStreak = 0;

// this PE's source outside Converse (CsdSetPollSource); ready is null if none
struct PollSource {
  CsdSourceReadyFn ready;
  CsdSourceRunFn run;
  void *arg;
};
static thread_local PollSource t_source = {nullptr, nullptr, nullptr};

// The source is polled only by the PE's outermost CsdScheduler loop, once the
// start function has returned: work of another runtime must not start in the
// middle of a handler that waits in a nested loop, nor during start-up. Every
// loop sets t_loopPollsSource at the top of each iteration. That needs no
// cleanup when a loop is left by a longjmp (a rescale), or parked for good
// after the main thread suspended (CthStandinCode).
static thread_local bool t_started = false;
static thread_local bool t_outermostRuns = false;
static thread_local bool t_loopPollsSource = false;

static inline bool sourceReady() {
  return t_source.ready && t_loopPollsSource && t_source.ready(t_source.arg);
}

static bool pollNodeQueuesFirst() {
  if (t_nodeStreak >= node_queue_max &&
      (!QueueEmpty(CpvAccess(CsdSchedQueue)) ||
       sourceReady())) {
    t_nodeStreak = 0; // local work's turn
    return false;
  }
  if (runTaken(CmiTakeNodeQueue()) ||
      runTaken(CmiTakeNodePrioQueueIfAhead())) {
    t_nodeStreak++;
    return true;
  }
  t_nodeStreak = 0;
  return false;
}

// +backend_poll_thread k: only every k-th rank polls -- plus the first rank of
// each communication device, which nothing else would progress (with k past
// the ranks per device, devices went unpolled and the run hung). Decided once
// per thread.
static thread_local int t_pollsProgress = -1;

// An iteration calls this at most once: on some backends an empty poll is a
// system call (the libfabric TCP provider's is a kevent). progress() also
// returns false while another thread polls the device (that thread delivers
// into this PE's thread queue) and, with +lci_poll_yields_to_mr, while memory
// is registered on it.
bool pollProgress()
{
  if (t_pollsProgress < 0)
    t_pollsProgress = CmiMyRank() % backend_poll_thread == 0 ||
                      comm_backend::threadMustPoll();
  //run what progress delivered by the two rules at the top, not after the
  //local message this iteration would reach next
  if (t_pollsProgress && comm_backend::progress())
    return pollUrgentQueue() || pollConverseThreadQueue() ||
           pollNodeQueuesFirst();
  return false; //polling progress doesn't count
}

#if CMK_TASKQUEUE
bool pollTaskQueue() { return runTaken(CmiTakeTaskQueue()); }
#endif

//poll this PE's source set by CsdSetPollSource
static bool pollSource() {
  // a source that stays ready takes turns with the PE's own queue
  if (t_sourceRan && !QueueEmpty(CpvAccess(CsdSchedQueue))) return false;
  const PollSource source = t_source; // ready() may replace it
  // ready() that removed the source shortened the list this iteration is going
  // through: count that as work, so that the next one looks at every queue
  if (!sourceReady()) return t_source.ready != source.ready;
  t_sourceRan = true;
  CmiSchedulerReleaseIdle();
  source.run(source.arg);
  return true;
}

//fills this PE's slot table and the list of handlers an iteration goes through
static void buildSlotTable() {
  std::vector<std::pair<QueuePollHandlerFn, unsigned int>> handlers;
  handlers.push_back(std::make_pair(pollConverseThreadQueue, 16));
  // ahead of the PE's own queue in the list; t_sourceRan makes them alternate
  if (t_source.ready) handlers.push_back(std::make_pair(pollSource, 1));
  handlers.push_back(std::make_pair(pollThreadPrioQueue, 16));
  handlers.push_back(std::make_pair(pollProgress, backend_poll_freq));
#if CMK_TASKQUEUE
  handlers.push_back(std::make_pair(pollTaskQueue, 1));
#endif
  // last: a node message that is not ahead of the PE's own yields to them
  handlers.push_back(std::make_pair(pollNodePrioQueue, 1));
  add_list_of_handlers(handlers);
  // In the list the network comes before the PE's own queue: a busy PE then
  // polls it in all iterations but those that start with its own queue.
  std::vector<QueuePollHandlerFn> &each = *CpvAccess(poll_each);
  std::iter_swap(std::find(each.begin(), each.end(), pollProgress),
                 std::find(each.begin(), each.end(), pollThreadPrioQueue));
}

int CsdSetPollSource(CsdSourceReadyFn ready, CsdSourceRunFn run, void *arg) {
  if (CmiSchedulerIsOld() || CmiSchedulerIsRandomized()) return 0;
  if (!CpvInitialized(poll_handlers))
    CmiAbort("CsdSetPollSource: call it on a PE, from the start function on");
  if (ready && !run) CmiAbort("CsdSetPollSource: ready without run");
  t_source = {ready, run, arg};
  buildSlotTable();
  return 1;
}

void CmiPollSourceStart(bool started) {
  t_started = started;
  t_outermostRuns = t_loopPollsSource = false;
  if (!started && t_source.ready) CsdSetPollSource(nullptr, nullptr, nullptr);
}

//called per PE, builds that PE's slot table
void CmiQueueRegisterInitThread() {
  //+old-scheduler and +randomized_msgq poll queues directly
  if (CmiSchedulerIsOld() || CmiSchedulerIsRandomized()) return;
  init_slot_table();
  buildSlotTable();
}

//will add queue polling functions
//called at node level (before threads created)
void CmiQueueRegisterInit() {
  //+old-scheduler and +randomized_msgq poll queues directly
  if (CmiSchedulerIsOld() || CmiSchedulerIsRandomized()) return;
  add_handler(pollConverseThreadQueue, 16);
  add_handler(pollNodePrioQueue, 1);
  add_handler(pollThreadPrioQueue, 16);
  add_handler(pollProgress, backend_poll_freq);
#if CMK_TASKQUEUE
  add_handler(pollTaskQueue, 1);
#endif
}

// The slot table picks the handler that goes first in this iteration, by weight.
// If it finds nothing, every other handler is called once, in the order of
// poll_each. A handler with k slots goes first in k of 64 calls. The caller's
// position in the table advances only here: counting iterations that end
// before the table would let regular traffic keep a slot from being reached.
static inline bool pollSlotThenEach(uint64_t &slot) {
  const QueuePollHandlerFn first =
      CpvAccess(poll_handlers)[slot++ & SCHED_TABLE_MASK];
  if (first()) return true;
  // by index: a handler can rebuild the list (CsdSetPollSource)
  const std::vector<QueuePollHandlerFn> &each = *CpvAccess(poll_each);
  for (size_t i = 0; i < each.size(); ++i)
    if (each[i] != first && each[i]()) return true;
  return false;
}

/**
 * The main scheduler loop for the Charm++ runtime.
 */
void CsdSchedulerRegistered() {

  const bool outermost = t_started && !t_outermostRuns;
  if (outermost) t_outermostRuns = true;
  // The outermost loop's position is kept between calls, so that calls shorter
  // than the table reach every slot. A loop inside a handler has its own: if it
  // moved the outer one's, that loop could start every pass with the same queue.
  static thread_local uint64_t t_slot = 0;
  uint64_t nestedSlot = 0;
  uint64_t &slot = outermost ? t_slot : nestedSlot;

  while (CmiStopFlag() == 0) {

    t_loopPollsSource = outermost;
    CcdRaiseCondition(CcdSCHEDLOOP);
    //always deliver shmem messages (+ipc) first, every iteration rather
    //than from a slot, as the old scheduler does: the drain only moves a
    //block onto a local queue, and the polls below then find it
    bool ipcDone = CmiSchedulerPollIpc();
    bool workDone = pollUrgentQueue() || pollConverseThreadQueue();
    //then node-level work, ahead of the PE's own (see top)
    if (!workDone) workDone = pollNodeQueuesFirst();
    if (!workDone) workDone = pollSlotThenEach(slot);
    if(!workDone && !ipcDone) {
      CmiSchedulerSetIdle();
    }
    CsdPeriodic();

  }
  t_loopPollsSource = false;
  if (outermost) t_outermostRuns = false;
}

/**
 * Similar to CsdSchedulerRegistered, but return when the queues
 * are empty, not when the scheduler is stopped.
 */
void CsdSchedulePollRegistered() {

  uint64_t slot = 0; // its own, as for a nested CsdSchedulerRegistered

  while(1){

    t_loopPollsSource = false;
    CcdRaiseCondition(CcdSCHEDLOOP);
    //same shmem drain as CsdSchedulerRegistered; a block handed to a
    //queue counts as work, so we don't return before it is handled
    bool ipcDone = CmiSchedulerPollIpc();
    bool workDone = pollUrgentQueue() || pollConverseThreadQueue();
    //then node-level work, ahead of the PE's own (see top)
    if (!workDone) workDone = pollNodeQueuesFirst();
    if (!workDone) workDone = pollSlotThenEach(slot);
    if(!workDone && !ipcDone) {
      //every queue was empty: done
      CmiSchedulerSetIdle();
      return;
    }
    CsdPeriodic();

  }
}
