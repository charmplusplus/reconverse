// Checks that a crash leaves a stack trace on stderr. With no argument a
// function three frames deep calls CmiAbort; with "segv" it dereferences a
// null pointer so the fatal-signal handler runs; with "+truecrash segv" the
// handler is not installed and the process dies without a trace. With
// "throw" PE 0, and with "throw_last" the last PE, throws an exception that
// nothing catches: the terminate handler aborts with its text. The ctest
// entries look for the function name, or that text, in the output.
#include "converse.h"
#include <stdexcept>
#include <stdio.h>
#include <string.h>

static volatile int *null_pointer = NULL;

CMI_NOINLINE void backtrace_test_leaf(int how) {
  if (how == 1)
    *null_pointer = 42;
  CmiAbort("backtrace test: deliberate abort");
}

CMI_NOINLINE void backtrace_test_middle(int how) {
  backtrace_test_leaf(how);
  printf("unreachable %d\n", how);
}

CmiStartFn mymain(int argc, char **argv) {
  const char *mode = argc > 1 ? argv[1] : "";
  if (strcmp(mode, "throw") == 0 || strcmp(mode, "throw_last") == 0) {
    int thrower = strcmp(mode, "throw") == 0 ? 0 : CmiNumPes() - 1;
    if (CmiMyPe() == thrower)
      throw std::runtime_error("backtrace test: deliberate exception");
    return 0;
  }
  int how = strcmp(mode, "segv") == 0 ? 1 : 0;
  if (CmiMyPe() == 0)
    backtrace_test_middle(how);
  return 0;
}

int main(int argc, char **argv) {
  ConverseInit(argc, argv, (CmiStartFn)mymain, 0, 0);
  return 0;
}
