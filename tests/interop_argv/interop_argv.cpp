// Library (interop) mode: the start function parses its options from rank 0's
// copy of argv, then ConverseInit returns to main. They must be gone from
// main's argv, as must the options Converse consumed. ctest passes +pe,
// +stacksize, the start function's "+startopt 3" and "+startflag", and "keep",
// which must survive.
#include "converse.h"
#include <cstring>

void StartInteropScheduler();

static int exit_handler;

static void exitHandler(void *msg) {
  CmiFree(msg);
  ConverseExit(0);
}

static void start(int, char **argv) {
  int value = 0;
  if (!CmiGetArgInt(argv, "+startopt", &value) || value != 3 ||
      !CmiGetArgFlag(argv, "+startflag"))
    CmiAbort("interop_argv: run it through ctest");
  exit_handler = CmiRegisterHandler(exitHandler);
  // every PE has its handler before any sends
  CmiBarrier();
}

int main(int argc, char **argv) {
  CharmLibInterOperate = 1;
  ConverseInit(argc, argv, start, 1, 0);

  if (CmiGetArgc(argv) != 2 || strcmp(argv[1], "keep") != 0) {
    for (int i = 1; argv[i] != nullptr; i++)
      CmiPrintf("interop_argv: left in argv: %s\n", argv[i]);
    CmiAbort("interop_argv: consumed options are still in main's argv");
  }
  if (CmiMyPe() == 0) {
    CmiPrintf("interop_argv: ok\n");
    void *msg = CmiAlloc(CmiMsgHeaderSizeBytes);
    CmiSetHandler(msg, exit_handler);
    CmiSyncBroadcastAllAndFree(CmiMsgHeaderSizeBytes, msg);
  }
  StartInteropScheduler();
  return 1; // not reached: exitHandler ends the process
}
