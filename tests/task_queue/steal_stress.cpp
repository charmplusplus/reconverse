// The task queue (taskqueue.h) by itself, with plain threads: one owner pushes
// and pops, the others steal, and every task must be taken exactly once.
//   steal_stress [thieves] [tasks]
// The owner keeps the queue nearly full part of the time, so that a slot is
// reused soon after a thief has claimed it: a thief that reads its task after
// claiming it then returns the newer task. That error needs the thief to be
// preempted between the two steps, so an incorrect queue fails often, not
// always.
//   steal_stress overflow
// One push more than the queue holds: must abort (CmiAbort), not lose a task.

#include "converse.h"
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <thread>
#include <vector>

static void stress(int thieves, int tasks) {
  TaskQueue q = TaskQueueCreate();
  std::unique_ptr<std::atomic<unsigned char>[]> taken(
      new std::atomic<unsigned char>[tasks + 1]);
  for (int i = 0; i <= tasks; i++) taken[i].store(0);
  std::atomic<bool> done{false};
  auto take = [&](void *task) { taken[(intptr_t)task].fetch_add(1); };

  std::vector<std::thread> threads;
  for (int i = 0; i < thieves; i++)
    threads.emplace_back([&] {
      while (!done.load()) {
        void *task = TaskQueueSteal(q);
        if (task) take(task);
      }
    });

  int next = 1;
  for (int round = 0; next <= tasks; round++) {
    const int fill = (round % 2) ? 4 : TaskQueueSize;
    while (next <= tasks && q->tail - q->head < fill)
      TaskQueuePush(q, (void *)(intptr_t)next++);
    for (int i = 0; i < fill / 4; i++) {
      void *task = TaskQueuePop(q);
      if (task) take(task);
    }
  }
  while (void *task = TaskQueuePop(q)) take(task);
  done.store(true);
  // A thief records the task it has claimed before it looks at done.
  for (auto &t : threads) t.join();

  int never = 0, repeated = 0;
  for (int i = 1; i <= tasks; i++) {
    if (taken[i].load() == 0) never++;
    if (taken[i].load() > 1) repeated++;
  }
  free(q);
  CmiPrintf("steal_stress: %d tasks, %d thieves: %d never taken, %d taken more than once\n",
            tasks, thieves, never, repeated);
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
  else
    stress(argc > 1 ? atoi(argv[1]) : 3, argc > 2 ? atoi(argv[2]) : 5000000);
  CmiExit(0);
}

int main(int argc, char **argv) {
  ConverseInit(argc, argv, start);
  return 0;
}
