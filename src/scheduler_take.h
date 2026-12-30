#ifndef _SCHEDULER_TAKE_H_
#define _SCHEDULER_TAKE_H_
// "Take" forms of the scheduler's message sources.
//
// Each function removes one message from its source and returns it, or
// returns nullptr when the source has nothing to give. They do not run the
// message and do not touch idle state. The registered scheduler's poll
// handlers are take + CmiHandleMessage; the randomized scheduler
// (+randomized_msgq) drains them into its pool instead.
//
// They are inline so a poll handler compiles to the same code as when the
// take was written out in its body.

#include "scheduler.h"
#include "cldb.h"
#if CMK_TASKQUEUE
#include "taskqueue.h"
CpvExtern(TaskQueue, CsdTaskQueue);
#endif

// converse-level node queue
inline void *CmiTakeNodeQueue() {
  ConverseNodeQueue<void *> *nodeQueue = CmiGetNodeQueue();
  if (!nodeQueue->empty()) {
    auto result = nodeQueue->pop();
    if (result) return result.value();
  }
  return nullptr;
}

// this PE's urgent queue: messages sent with CmiSyncSendAndFreeUrgent. Every
// loop takes from it before any other source, so such a message does not wait
// behind the thread queue's FIFO. The mark is cleared as the message is taken:
// it applies to one send, so a handler that sends the buffer on (or a copy of
// it) with an ordinary send sends an ordinary message.
inline void *CmiTakeUrgent(ConverseQueue<void *> *queue) {
  auto r = queue->pop();
  if (!r) return nullptr;
  ((CmiMessageHeader *)*r)->urgent = 0;
  return *r;
}
inline void *CmiTakeUrgentQueue() { return CmiTakeUrgent(CmiGetUrgentQueue(CmiMyRank())); }

// converse-level thread queue
inline void *CmiTakeThreadQueue() {
  ConverseQueue<void *> *queue = CmiGetQueue(CmiMyRank());
  // An empty queue costs pop() one load (ThreadQueue in queue.h). A message
  // whose producer has taken its ticket but not yet stored it, and with
  // +thread_queue_per_producer one whose count increment ran ahead of its
  // enqueue, is taken on a later call.
  auto r = queue->pop();
  return r ? *r : nullptr;
}

// node priority queue (CsdNodeQueue)
inline void *CmiTakeNodePrioQueue() {
  // Check the queue length before reaching for the lock. CmiTryLock is a
  // CAS on a single process-wide cacheline, and an idle PE would otherwise
  // execute it on every loop iteration; with many PEs per process that one
  // line dominates the scheduler loop and so the latency of noticing any
  // message at all. Measured at 1 process x 120 PEs: 4201 ns per idle
  // iteration before, 88 ns after.
  if (CsdNodeQueueLenGet() > 0 &&
      CmiTryLock(CsvAccess(CsdNodeQueueLock)) == 0) {
    if (!QueueEmpty(CsvAccess(CsdNodeQueue))) {
      void *msg = QueueTop(CsvAccess(CsdNodeQueue));
      QueuePop(CsvAccess(CsdNodeQueue));
      CsdNodeQueueLenAdd(-1);
      CmiUnlock(CsvAccess(CsdNodeQueueLock));
      return msg;
    }
    CmiUnlock(CsvAccess(CsdNodeQueueLock));
  }
  return nullptr;
}

// node priority queue, but only a message that would not run after this
// PE's own queued work: its priority is at least as high as the head of
// CsdSchedQueue, or CsdSchedQueue is empty. Classic Converse took a node
// priority message ahead of local work only when strictly higher (ties went
// to local work); ties go to the node message here, because a node message
// is node-level work placed there to be done soonest by whichever PE is free
// (issue #268). A lower-priority node message is left for CmiTakeNodePrioQueue.
inline void *CmiTakeNodePrioQueueIfAhead() {
  // same length check before the lock as CmiTakeNodePrioQueue
  if (CsdNodeQueueLenGet() > 0 &&
      CmiTryLock(CsvAccess(CsdNodeQueueLock)) == 0) {
    Queue nodeQ = CsvAccess(CsdNodeQueue);
    Queue localQ = CpvAccess(CsdSchedQueue);
    void *msg = nullptr;
    if (!QueueEmpty(nodeQ) &&
        QueueTopPriority(nodeQ) <= QueueTopPriority(localQ)) {
      msg = QueueTop(nodeQ);
      QueuePop(nodeQ);
      CsdNodeQueueLenAdd(-1);
    }
    CmiUnlock(CsvAccess(CsdNodeQueueLock));
    return msg;
  }
  return nullptr;
}

// this PE's thread priority queue (CsdSchedQueue)
inline void *CmiTakeThreadPrioQueue() {
  if (!QueueEmpty(CpvAccess(CsdSchedQueue))) {
    void *msg = QueueTop(CpvAccess(CsdSchedQueue));
    QueuePop(CpvAccess(CsdSchedQueue));
    return msg;
  }
  return nullptr;
}

#if CMK_TASKQUEUE
// this PE's work-stealing task queue
inline void *CmiTakeTaskQueue() { return TaskQueuePopLocal(); }
#endif

// The seed balancer's queue is one more source; its take is CldTakeSeed
// (cldb.h), defined by the strategy.

#endif
