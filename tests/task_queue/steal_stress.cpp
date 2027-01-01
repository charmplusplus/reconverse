// The task queue (taskqueue.h) by itself, with plain threads: one owner pushes
// and pops, the others steal, and every task must be taken exactly once.
//   steal_stress [thieves] [tasks]
// Two phases alternate. "reuse": the queue is full, and the owner pushes as soon
// as a thief has claimed a task, which puts the new task into the slot just
// claimed; each thief steals only with a permit, so that the owner keeps up.
// "last": at most two tasks, which the owner and the thieves compete for. Each
// phase runs until what it is for has happened; if it never does, the test
// hangs (ctest's time limit). The errors themselves need unlucky timing, so an
// incorrect queue fails often, not always. The queue's indices start just below
// 2^31 in one run and just below 2^32 in the other, and pass it.
//   steal_stress overflow
// One push more than the queue holds: must abort (CmiAbort), not lose a task.

#include "converse.h"
#include <atomic>
#include <climits>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <thread>
#include <vector>

static void stress(int thieves, int tasks, taskq_idx start) {
  TaskQueue q = TaskQueueCreate();
  q->head = q->tail = start;
  std::unique_ptr<std::atomic<unsigned char>[]> taken(
      new std::atomic<unsigned char>[tasks + 1]);
  for (int i = 0; i <= tasks; i++) taken[i].store(0);
  std::atomic<bool> done{false};
  std::atomic<bool> needPermit{true};
  std::atomic<int> permits{0};
  std::atomic<int> stolen{0};
  auto take = [&](void *task) { taken[(intptr_t)task].fetch_add(1); };

  std::vector<std::thread> threads;
  for (int i = 0; i < thieves; i++)
    threads.emplace_back([&] {
      while (!done.load()) {
        if (needPermit.load()) {
          int n = permits.load();
          if (n <= 0 || !permits.compare_exchange_strong(n, n - 1)) {
            std::this_thread::yield();
            continue;
          }
        }
        void *task = TaskQueueSteal(q);
        if (task) {
          take(task);
          stolen.fetch_add(1, std::memory_order_relaxed);
        }
      }
    });

  int next = 1;
  auto push = [&] { TaskQueuePush(q, (void *)(intptr_t)next++); };
  auto pop = [&] {
    void *task = TaskQueuePop(q);
    if (task) take(task);
    return task != NULL;
  };
  int reused = 0, lastOwner = 0, lastThief = 0;
  while (next <= tasks) {
    // reuse
    needPermit.store(true);
    while (next <= tasks && TaskQueueDiff(q->tail, q->head) < TaskQueueSize) push();
    for (int k = 0; k < 4096 && next <= tasks; k++) {
      permits.fetch_add(1);
      // The only way out is a steal: the owner does not pop here.
      for (int spin = 0; TaskQueueDiff(q->tail, q->head) >= TaskQueueSize; spin++) {
        CmiMemoryReadFence();
        if (spin > 1000) std::this_thread::yield();
      }
      push();
      reused++;
    }
    while (pop()) {}
    // last
    needPermit.store(false);
    for (int k = 0; next <= tasks && (k < 8192 || !lastOwner || !lastThief); k++) {
      for (int i = 0; i < 2 && next <= tasks; i++) push();
      for (int i = 0; i < 2; i++)
        if (pop()) lastOwner++;
        else lastThief++;
    }
  }
  while (pop()) {}
  done.store(true);
  // A thief records the task it has claimed before it looks at done.
  for (auto &t : threads) t.join();

  int never = 0, repeated = 0;
  for (int i = 1; i <= tasks; i++) {
    if (taken[i].load() == 0) never++;
    if (taken[i].load() > 1) repeated++;
  }
  free(q);
  CmiPrintf("steal_stress: %d tasks, %d thieves, %d stolen, %d slots reused, last tasks %d owner %d thieves: "
            "%d never taken, %d taken more than once\n",
            tasks, thieves, stolen.load(), reused, lastOwner, lastThief, never, repeated);
  if (!reused || !lastOwner || !lastThief) CmiAbort("steal_stress: a phase did not run");
  if (never || repeated) CmiAbort("steal_stress: failed");
}

static void overflow() {
  TaskQueue q = TaskQueueCreate();
  for (int i = 1; i <= TaskQueueSize; i++) TaskQueuePush(q, (void *)(intptr_t)i);
  CmiPrintf("steal_stress: queue full\n");
  TaskQueuePush(q, (void *)(intptr_t)(TaskQueueSize + 1));
  CmiPrintf("steal_stress: pushed into a full queue\n");
}

static void start(int argc, char **argv) {
  if (CmiMyPe() != 0) return;
  if (argc > 1 && strcmp(argv[1], "overflow") == 0)
    overflow();
  else {
    const int thieves = argc > 1 ? atoi(argv[1]) : 3;  // at least 1
    const int tasks = argc > 2 ? atoi(argv[2]) : 3000000;
    stress(thieves, tasks, (taskq_idx)INT_MAX - 1000);
    stress(thieves, tasks, UINT_MAX - 1000);
  }
  CmiExit(0);
}

int main(int argc, char **argv) {
  ConverseInit(argc, argv, start);
  return 0;
}
