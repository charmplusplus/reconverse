// The LCI backend's command-line flags are removed from argv however many
// processes the job has (doc/internals/comm-backend.md, "Startup"). A job of
// one process does not start LCI, and before parseArgs the flags stayed in
// argv there. ctest passes every flag, with a value where it takes one, and
// nothing else, so nothing may be left after ConverseInit.
#include "converse.h"

static void mymain(int argc, char **argv) {
  int left = CmiGetArgc(argv) - 1;
  for (int i = 1; argv[i] != NULL; i++)
    CmiPrintf("lci_args: PE %d: '%s' was left in argv\n", CmiMyPe(), argv[i]);
  if (left != 0)
    CmiAbort("lci_args: %d argument(s) left in argv on PE %d", left,
             CmiMyPe());
  if (CmiMyPe() == 0) {
    CmiPrintf("lci_args: every LCI flag consumed, %d process(es)\n",
              CmiNumNodes());
    CmiPrintf("All tests passed\n");
  }
  CmiExit(0);
}

int main(int argc, char **argv) { ConverseInit(argc, argv, mymain); }
