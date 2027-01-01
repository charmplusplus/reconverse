// The task queue (taskqueue.h) by itself, with plain threads: one owner pushes
// and pops, the others steal, and every task must be taken exactly once.
//   steal_stress [thieves] [tasks]
// The owner alternates between a nearly full queue, where a slot is reused as
// soon as a thief has claimed it, and one of at most two tasks, where owner and
// thieves want the same task. The errors need unlucky timing, so an incorrect
// queue fails often, not always. The queue's indices start just below 2^31 in
// one run and just below 2^32 in the other, and pass it.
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
  std::atomic<int> stolen{0};
  auto take = [&](void *task) { taken[(intptr_t)task].fetch_add(1); };

  std::vector<std::thread> threads;
  for (int i = 0; i < thieves; i++)
    threads.emplace_back([&] {
      while (!done.load()) {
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
  auto fill = [&] {
    while (next <= tasks && TaskQueueDiff(q->tail, q->head) < TaskQueueSize) push();
  };
  // Wait for a first steal: a queue that never lets a thief have a task hangs
  // here (ctest's time limit).
  fill();
  while (thieves > 0 && stolen.load() == 0) std::this_thread::yield();
  while (next <= tasks) {
    for (int round = 0; round < 4; round++) {
      fill();
      for (int i = 0; i < TaskQueueSize / 4; i++) pop();
    }
    while (pop()) {}
    for (int k = 0; k < 1024; k++) {
      for (int i = 0; i < 2 && next <= tasks; i++) push();
      pop();
      pop();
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
  CmiPrintf("steal_stress: %d tasks, %d thieves, %d stolen: %d never taken, %d taken more than once\n",
            tasks, thieves, stolen.load(), never, repeated);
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
    const int thieves = argc > 1 ? atoi(argv[1]) : 3;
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
