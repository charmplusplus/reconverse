// The PE thread queue (ThreadQueue in src/queue.h) with segments of 1 to 4
// slots, so that nearly every push meets a segment boundary and segments go
// round the free list all the time (reconverse #340 review). The runtime's
// 1024-slot segments reach that code once per 1024 messages, which ordinary
// tests barely do.
//
// For each segment size, `producers` threads push in epochs of `per` messages
// each, and the PE's own thread takes them, sometimes pushing to the queue
// itself, sometimes sleeping so that segments pile up. At the end of an epoch
// nothing is pushed until the consumer has every message, so a producer stuck
// in a wait shows up as a hang (reported by a watchdog) instead of being
// rescued by later traffic. Producers yield or sleep at random to vary the
// interleavings. Checks: every message exactly once, FIFO per producer, the
// queue empty at the end of each epoch, and no more segments than an epoch's
// messages fill: each epoch starts with the queue drained, so its backlog is
// at most what was pushed in it.
//
// Usage: thread_queue_stress +pe 1 [producers] [epochs] [per]
#include "converse.h"
#include "queue.h"
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <thread>
#include <vector>

static int producers = 4;
static long epochs = 200, per = 200;
static const int kTimeoutSeconds = 20;

static void *encode(uint64_t p, uint64_t seq) {
  return reinterpret_cast<void *>(((p + 1) << 40) | (seq + 1));
}

// About `us` microseconds. On Windows a sleep lasts at least a timer tick, so
// this test took 36 s there with sleeps; it waits there by yielding instead.
static void delayUs(unsigned us) {
#ifdef _WIN32
  auto end = std::chrono::steady_clock::now() + std::chrono::microseconds(us);
  while (std::chrono::steady_clock::now() < end) std::this_thread::yield();
#else
  std::this_thread::sleep_for(std::chrono::microseconds(us));
#endif
}

static void maybeDelay(std::minstd_rand &rng, unsigned permille) {
  unsigned r = rng();
  if (r % 1000 >= permille) return;
  unsigned us = (r / 1000) % 100;
  if (us < 50)
    std::this_thread::yield();
  else
    delayUs(us);
}

template <uint64_t SegSize>
static bool run() {
  ThreadQueue<void *, SegSize> q;
  const int P = producers;
  std::atomic<long> epoch{0};    // epoch the producers may push in
  std::atomic<long> received{0}; // by the consumer, all epochs
  std::atomic<bool> stop{false};
  std::vector<std::thread> threads;
  for (int p = 0; p < P; p++) {
    threads.emplace_back([&, p] {
      std::minstd_rand rng(1000 + p);
      uint64_t seq = 0;
      for (long e = 0; e < epochs; e++) {
        while (epoch.load(std::memory_order_acquire) < e) {
          if (stop.load(std::memory_order_relaxed)) return;
          std::this_thread::yield();
        }
        for (long i = 0; i < per; i++) {
          q.push(encode(p, seq++));
          maybeDelay(rng, 20);
        }
      }
    });
  }

  // a hang is reported, and ends the run, instead of waiting for the ctest timeout
  std::atomic<bool> done{false};
  std::thread watchdog([&] {
    long last = -1;
    auto since = std::chrono::steady_clock::now();
    while (!done.load(std::memory_order_acquire)) {
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
      long now = received.load(std::memory_order_relaxed) + epoch.load(std::memory_order_relaxed);
      auto t = std::chrono::steady_clock::now();
      if (now != last) {
        last = now;
        since = t;
      } else if (t - since > std::chrono::seconds(kTimeoutSeconds)) {
        std::printf("thread_queue_stress: FAIL: %d-slot segments: no progress for %d s in "
                    "epoch %ld, %ld messages taken\n", (int)SegSize, kTimeoutSeconds,
                    epoch.load(), received.load());
        std::fflush(stdout);
        std::_Exit(2);
      }
    }
  });

  bool ok = true;
  std::vector<uint64_t> next(P + 1, 0);
  uint64_t selfPushed = 0;
  long maxSelf = 0; // the most the consumer pushed to itself in one epoch
  size_t sizeSum = 0;
  std::minstd_rand rng(12345);
  for (long e = 0; e < epochs && ok; e++) {
    const long want = (e + 1) * (long)P * per;
    long total = (long)e * P * per;
    const uint64_t selfAtStart = selfPushed;
    while (ok && (total < want || next[P] < selfPushed)) {
      unsigned r = rng();
      if (r % 1000 < 50) q.push(encode(P, selfPushed++)); // the consumer pushes to itself
      if (r % 4096 == 7) delayUs(200); // let segments pile up
      if (r % 64 == 3) sizeSum += q.size(); // an estimate; called for coverage
      if (r % 2 == 0 && q.empty()) continue;
      auto m = q.pop();
      if (!m) continue;
      uint64_t v = reinterpret_cast<uint64_t>(*m);
      uint64_t p = (v >> 40) - 1, s = (v & ((1ull << 40) - 1)) - 1;
      if (p > (uint64_t)P || s != next[p]) {
        std::printf("thread_queue_stress: FAIL: %d-slot segments, epoch %ld: from producer "
                    "%llu got seq %llu, expected %llu\n", (int)SegSize, e,
                    (unsigned long long)p, (unsigned long long)s,
                    (unsigned long long)(p <= (uint64_t)P ? next[p] : 0));
        ok = false;
        break;
      }
      next[p]++;
      if (p < (uint64_t)P) {
        total++;
        received.store(total, std::memory_order_relaxed);
      }
    }
    if ((long)(selfPushed - selfAtStart) > maxSelf) maxSelf = (long)(selfPushed - selfAtStart);
    if (ok && !q.empty()) {
      std::printf("thread_queue_stress: FAIL: %d-slot segments: a message left over after "
                  "epoch %ld\n", (int)SegSize, e);
      ok = false;
    }
    if (ok && q.size() != 0) {
      std::printf("thread_queue_stress: FAIL: %d-slot segments: size() is %zu after epoch %ld "
                  "was drained\n", (int)SegSize, q.size(), e);
      ok = false;
    }
    epoch.store(e + 1, std::memory_order_release);
  }
  stop.store(true);
  for (auto &t : threads) t.join();
  done.store(true, std::memory_order_release);
  watchdog.join();
  if (!ok) return false;

  // The queue allocates only when every segment is in the chain, which holds
  // the backlog plus a partly taken head and a partly filled tail.
  size_t segs = q.segments();
  size_t bound = (size_t)((P * per + maxSelf + (long)SegSize - 1) / (long)SegSize) + 4;
  std::printf("thread_queue_stress: %d-slot segments: %ld messages from %d producers and %llu "
              "from the consumer; %zu segments allocated (bound %zu), %zu recycled\n",
              (int)SegSize, epochs * P * per, P, (unsigned long long)selfPushed, segs, bound,
              q.recycledSegments());
  (void)sizeSum;
  if (q.recycledSegments() == 0 || segs > bound) {
    std::printf("thread_queue_stress: FAIL: %d-slot segments: %zu allocated (bound %zu), %zu "
                "recycled\n", (int)SegSize, segs, bound, q.recycledSegments());
    return false;
  }
  return true;
}

static void moduleInit(int argc, char **argv) {
  argc = CmiGetArgc(argv);
  if (argc > 1) producers = atoi(argv[1]);
  if (argc > 2) epochs = atol(argv[2]);
  if (argc > 3) per = atol(argv[3]);
  if (CmiMyPe() == 0) {
    bool ok = producers >= 1 && run<1>() && run<2>() && run<3>() && run<4>();
    std::printf("thread_queue_stress: %s\n", ok ? "PASS" : "FAIL");
    std::fflush(stdout);
    CmiExit(ok ? 0 : 1);
  }
}

int main(int argc, char **argv) {
  ConverseInit(argc, argv, moduleInit, 0, 0);
  return 0;
}
