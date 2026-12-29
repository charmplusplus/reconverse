// ConverseInit with initret returns to the caller on rank 0, which goes on to
// parse its own argv (NAMD). The options the PEs consumed must be gone from it,
// and the run must have honored the IPC ones. ctest passes +pe, the options,
// one of
//   -expect-cutoff <bytes>   the pool is up with this cutoff
//   -expect-off              there is no pool
// and "keep", which must survive.
#include "converse.h"
#include <cstdlib>
#include <cstring>

// ranks other than 0: returning ends the PE
static void otherRanks(int argc, char **argv) {}

int main(int argc, char **argv) {
  ConverseInit(argc, argv, otherRanks, 1, 1);

  static const char *const gone[] = {
      "+ipc",       "+noipc",        "+ipcmode",       "++ipcpoolsize",
      "++ipccutoff", "+stacksize",   "++server-port",  "+show_cpu_topology"};
  for (int i = 1; argv[i] != nullptr; i++)
    for (const char *opt : gone)
      if (strncmp(argv[i], opt, strlen(opt)) == 0)
        CmiAbort("ipc_argv: %s is still in the caller's argv", argv[i]);

  const int off = CmiGetArgFlag(argv, "-expect-off");
  CmiInt8 cutoff = 0;
  const int expectCutoff = CmiGetArgLong(argv, "-expect-cutoff", &cutoff);
  if (!off && !expectCutoff)
    CmiAbort("ipc_argv: run it through ctest");
  if (CmiGetArgc(argv) != 2 || strcmp(argv[1], "keep") != 0)
    CmiAbort("ipc_argv: the program's own arguments changed");

  if (off) {
    if (CmiIpcEnabled())
      CmiAbort("ipc_argv: +noipc was given and there is a pool");
  } else {
    if (!CmiIpcEnabled())
      CmiAbort("ipc_argv: +ipc was given and there is no pool");
    if (CmiRecommendedIpcBlockCutoff() != (size_t)cutoff)
      CmiAbort("ipc_argv: cutoff %zu, expected %ld",
               (size_t)CmiRecommendedIpcBlockCutoff(), (long)cutoff);
  }
  CmiPrintf("[%d] ipc_argv ok\n", CmiMyPe());
  ConverseExit();
  return 0;
}
