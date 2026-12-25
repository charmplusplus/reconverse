// CmiWallTimer makes no clock_gettime(CLOCK_REALTIME) call.
//
// Run with clockshim preloaded (LD_PRELOAD on Linux, DYLD_INSERT_LIBRARIES on
// macOS). While the shim is armed, each CLOCK_REALTIME read of the armed
// thread is counted and returns the time 1000 s early. PE 0 reads CmiWallTimer
// once unarmed, arms the shim, makes one clock_gettime(CLOCK_REALTIME) call of
// its own, which the shim must count (so it intercepts the calls), then calls
// CmiWallTimer 1000 times. Those calls must make no counted read, and no value
// may be below the one before. Not covered: a timer that reads the system
// clock through another call (gettimeofday, a raw syscall) or on another
// thread.
//
// Before arming, it also checks that CmiInitTime() + CmiWallTimer() is the
// system clock's time to within a day: CmiInitTime counts from 1970, not from
// the steady clock's epoch (boot time on Linux and macOS).
#include <dlfcn.h>
#include <time.h>
#include "converse.h"

static void start(int argc, char **argv) {
  if (CmiMyPe() == 0) {
    void (*arm)(int) = (void (*)(int))dlsym(RTLD_DEFAULT, "clockshim_arm");
    long (*reads)(void) = (long (*)(void))dlsym(RTLD_DEFAULT, "clockshim_reads");
    if (!arm || !reads)
      CmiAbort("walltimer_steady: clockshim is not preloaded");
    const double off = CmiInitTime() + CmiWallTimer() - (double)time(NULL);
    if (off < -86400 || off > 86400)
      CmiAbort("walltimer_steady: CmiInitTime() + CmiWallTimer() is %.0f s "
               "from the system clock's time", off);
    double prev = CmiWallTimer();
    arm(1);
    const long r0 = reads();
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    const long r1 = reads();
    int back = 0;
    for (int i = 0; i < 1000; i++) {
      const double t = CmiWallTimer();
      if (t < prev)
        back++;
      prev = t;
    }
    const long r2 = reads();
    arm(0);
    if (r1 - r0 != 1)
      CmiAbort("walltimer_steady: the shim counted %ld of the test's one "
               "CLOCK_REALTIME read", r1 - r0);
    if (r2 - r1 != 0 || back != 0)
      CmiAbort("walltimer_steady: in 1000 calls CmiWallTimer read "
               "CLOCK_REALTIME %ld times and went back %d times",
               r2 - r1, back);
    CmiPrintf("walltimer_steady: the shim counted the test's own read; "
              "1000 CmiWallTimer calls read CLOCK_REALTIME 0 times and never "
              "went back\n");
    CmiExit(0);
  }
}

int main(int argc, char **argv) {
  ConverseInit(argc, argv, start, 0, 0);
  return 0;
}
