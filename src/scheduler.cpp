// Shared scheduler entry points.
//
// The loops themselves live in the two implementation files:
//   scheduler_registered.cpp  queue registration + slot table (default)
//   scheduler_old.cpp         original hardcoded chain (+old-scheduler)
//   scheduler_randomized.cpp  random draw from one pool (+randomized_msgq)
// This file picks between them and holds the pieces both share.

#include "scheduler.h"
#include <chrono>

// false => registered scheduler (the default). Written once by
// CmiSchedulerInitArgs() on the main thread, before CmiStartThreads() spawns
// any PE, and only read from then on, so no synchronization is needed.
bool _Cmi_useOldScheduler = false;

// Written the same way as _Cmi_useOldScheduler.
bool _Cmi_useRandomizedScheduler = false;
uint64_t _Cmi_randomizedSeed = 0;
bool _Cmi_randomizedSeedGiven = false;

void CmiSchedulerInitArgs(char **argv) {
  _Cmi_useOldScheduler = CmiGetArgFlagDesc(
      argv, "+old-scheduler",
      "Use the original hardcoded scheduler loop instead of the default "
      "registered-queue scheduler");
  _Cmi_useRandomizedScheduler = CmiGetArgFlagDesc(
      argv, "+randomized_msgq",
      "Run messages in uniformly random order from one pool fed by every "
      "message source (debugging; ignores priorities and FIFO order)");
  CmiInt8 seed = 0;
  if (CmiGetArgLongDesc(argv, "+randomized_seed", &seed,
                        "Base seed for +randomized_msgq (default: from the "
                        "wall clock)")) {
    _Cmi_randomizedSeed = (uint64_t)seed;
    _Cmi_randomizedSeedGiven = true;
  } else {
    _Cmi_randomizedSeed = (uint64_t)std::chrono::duration_cast<
        std::chrono::microseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
  }
  if (_Cmi_useRandomizedScheduler && _Cmi_useOldScheduler)
    CmiAbort("+randomized_msgq cannot be combined with +old-scheduler: the "
             "randomized loop replaces the scheduler loop, so pick one");
}

// Idle bookkeeping, shared so both implementations raise the same conditions.
void CmiSchedulerReleaseIdle() {
  if (CmiGetIdle()) {
    CmiSetIdle(false);
    CcdRaiseCondition(CcdPROCESSOR_END_IDLE);
  }
}

void CmiSchedulerSetIdle() {
  if (!CmiGetIdle()) {
    CmiSetIdle(true);
    CmiSetIdleTime(CmiWallTimer());
    CcdRaiseCondition(CcdPROCESSOR_BEGIN_IDLE);
  }
  // if already idle, call still idle and (maybe) long idle
  else {
    CcdRaiseCondition(CcdPROCESSOR_STILL_IDLE);
    // the clock costs as much as the rest of an idle pass, so not every time
    static thread_local unsigned t_stillIdle = 0;
    if (++t_stillIdle % 64 == 0 && CmiWallTimer() - CmiGetIdleTime() > 10.0) {
      CcdRaiseCondition(CcdPROCESSOR_LONG_IDLE);
    }
  }
}

// Messages from peer processes on this host arrive in the shared-memory pool
// rather than through the network backend, so every loop has to drain it --
// including CsdSchedulePoll, or a program that waits inside it would never
// see a message a peer put in the pool.
//
// The device copies of regions are polled here too, for the same reason:
// every loop calls this once per iteration.
bool CmiSchedulerPollIpc() {
  bool device = CmiRegionDevicePoll();
  CmiIpcManager *manager = CsvAccess(coreIpcManager_);
  if (manager == nullptr) return device;
  // every block waiting for this PE: one at a time per pass left messages
  // queued for hundreds of microseconds under heavy traffic
  bool got = CmiDeliverIpcInbox(manager) > 0 || device;
  // this PE's counters that a host peer completed through shared memory
  // (conv-region-shm.cpp): one load when there are none
  char *heads = CmiRegionFiredHeads.load(std::memory_order_acquire);
  if (heads != nullptr &&
      reinterpret_cast<std::atomic<uint32_t> *>(
          heads + (size_t)CmiMyRank() * CMI_CACHE_LINE_SIZE)
              ->load(std::memory_order_relaxed) != 0)
    got = CmiRegionTakeFired() > 0 || got;
  return got;
}

/**
 * The main scheduler loop for the Charm++ runtime.
 */
void CsdScheduler() {
  if (CmiSchedulerIsOld()) CsdSchedulerOld();
  else if (CmiSchedulerIsRandomized()) CsdSchedulerRandomized();
  else CsdSchedulerRegistered();
}

/**
 * Similar to CsdScheduler, but return when the queues
 * are empty, not when the scheduler is stopped. A thread queue can look empty
 * with messages in it for a moment (see scheduler_registered.cpp), so a caller
 * waiting for a message polls until it arrives.
 */
void CsdSchedulePoll() {
  if (CmiSchedulerIsOld()) CsdSchedulePollOld();
  else if (CmiSchedulerIsRandomized()) CsdSchedulePollRandomized();
  else CsdSchedulePollRegistered();
}

int CsdScheduler(int maxmsgs){
  if (maxmsgs < 0) {
    //reset stop flag
    CmiGetState()->stopFlag = 0;
    CsdScheduler(); //equivalent to CsdScheduleForever in old converse
  }
  else CsdSchedulePoll(); //not implementing CsdScheduleCount
  return 0;

}

void CqsEnqueueGeneral(Queue q, void *Message, int strategy, int priobits,
                         unsigned int *prioptr){
          // FIFO strategies go to the back of their priority level, LIFO
          // strategies to the front. Bitvector priorities (BFIFO/BLIFO) are
          // not supported yet and are queued at priority 0.
          switch (strategy){
            case CQS_QUEUEING_FIFO:
              QueuePush(q, Message, 0);
              break;
            case CQS_QUEUEING_LIFO:
              QueuePushFront(q, Message, 0);
              break;
            case CQS_QUEUEING_IFIFO:
              QueuePush(q, Message, (int)prioptr[0]);
              break;
            case CQS_QUEUEING_ILIFO:
              QueuePushFront(q, Message, (int)prioptr[0]);
              break;
            case CQS_QUEUEING_LFIFO:
              QueuePush(q, Message, ((long long*)prioptr)[0]);
              break;
            case CQS_QUEUEING_LLIFO:
              QueuePushFront(q, Message, ((long long*)prioptr)[0]);
              break;
            default:
              // unknown or unsupported strategy, default to FIFO
              QueuePush(q, Message, 0);
              break;
          }
}

//network progress
void CmiNetworkProgress(){
  comm_backend::progress();
}

void CmiMachineProgressImpl() { CmiNetworkProgress(); }
