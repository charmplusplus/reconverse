// The classic options +commap and +idlepoll are accepted and removed from argv,
// both from the caller's array (initret, as NAMD calls ConverseInit) and from
// the start function's. ctest passes +pe, the options and "keep", which must
// survive. The run-size entries (+p, ++ppn, ++quiet, the classic layout
// options that are refused) use the program too.
#include "converse.h"
#include <cstring>

static void check(char **argv) {
  if (CmiGetArgc(argv) != 2 || strcmp(argv[1], "keep") != 0) {
    for (int i = 1; argv[i] != nullptr; i++)
      CmiPrintf("classic_args: left in argv: %s\n", argv[i]);
    CmiAbort("classic_args: FAIL");
  }
}

// ranks other than 0: returning ends the PE
static void otherRanks(int, char **argv) { check(argv); }

int main(int argc, char **argv) {
  ConverseInit(argc, argv, otherRanks, 1, 1);
  check(argv);
  CmiPrintf("classic_args: ok (PE %d)\n", CmiMyPe());
  ConverseExit();
  return 0;
}
