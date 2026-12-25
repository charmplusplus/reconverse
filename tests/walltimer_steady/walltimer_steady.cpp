// CmiWallTimer does not follow steps of the system clock.
//
// Run with clockshim preloaded (LD_PRELOAD on Linux, DYLD_INSERT_LIBRARIES on
// macOS). While the shim is armed, every second CLOCK_REALTIME read of the
// armed thread is one second early. PE 0 arms it, checks with two reads of
// its own that the shim is active, then reads CmiWallTimer 1000 times and
// requires that no value is below the one before it. A timer built on
// CLOCK_REALTIME goes back by a second on every second read.
#include <dlfcn.h>
#include <time.h>
#include "converse.h"

static void start(int argc, char **argv) {
  if (CmiMyPe() == 0) {
    void (*arm)(int) = (void (*)(int))dlsym(RTLD_DEFAULT, "clockshim_arm");
    if (!arm)
      CmiAbort("walltimer_steady: clockshim is not preloaded");
    arm(1);
    struct timespec a, b;
    clock_gettime(CLOCK_REALTIME, &a);
    clock_gettime(CLOCK_REALTIME, &b);
    const double step = (b.tv_sec - a.tv_sec) + (b.tv_nsec - a.tv_nsec) / 1e9;
    double prev = CmiWallTimer();
    int back = 0;
    for (int i = 0; i < 1000; i++) {
      const double t = CmiWallTimer();
      if (t < prev)
        back++;
      prev = t;
    }
    arm(0);
    if (step < 0.5)
      CmiAbort("walltimer_steady: the shim did not step CLOCK_REALTIME "
               "(second read minus first: %f s)", step);
    if (back > 0)
      CmiAbort("walltimer_steady: CmiWallTimer went back %d times in 1000 "
               "reads while CLOCK_REALTIME stepped", back);
    CmiPrintf("walltimer_steady: CLOCK_REALTIME stepped by %.3f s; "
              "CmiWallTimer did not go back in 1000 reads\n", step);
    CmiExit(0);
  }
}

int main(int argc, char **argv) {
  ConverseInit(argc, argv, start, 0, 0);
  return 0;
}
