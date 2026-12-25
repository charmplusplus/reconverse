// Interposes clock_gettime for the walltimer_steady test. After
// clockshim_arm(1), every second CLOCK_REALTIME read of the calling thread
// returns the time one second early, as a system clock that steps back would.
// Other clocks, other threads and unarmed reads are unchanged.
#if defined(__linux__)
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <dlfcn.h>
#endif
#include <time.h>
#ifndef __THROW
#define __THROW
#endif

static thread_local int armed;
static thread_local unsigned long reads;

extern "C" __attribute__((visibility("default"))) void clockshim_arm(int on) {
  armed = on;
}

static int perturb(clockid_t c, struct timespec *t, int r) {
  if (r == 0 && armed && c == CLOCK_REALTIME && (++reads & 1))
    t->tv_sec -= 1;
  return r;
}

#if defined(__APPLE__)
static int shim_clock_gettime(clockid_t c, struct timespec *t) {
  return perturb(c, t, clock_gettime(c, t));
}
__attribute__((used)) static struct {
  const void *repl;
  const void *orig;
} interposers[] __attribute__((section("__DATA,__interpose"))) = {
    {(const void *)shim_clock_gettime, (const void *)clock_gettime}};
#else
extern "C" __attribute__((visibility("default"))) int
clock_gettime(clockid_t c, struct timespec *t) __THROW {
  static int (*real)(clockid_t, struct timespec *);
  if (!real)
    real = (int (*)(clockid_t, struct timespec *))dlsym(RTLD_NEXT,
                                                         "clock_gettime");
  return perturb(c, t, real(c, t));
}
#endif
