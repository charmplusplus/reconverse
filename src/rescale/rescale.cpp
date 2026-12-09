// No-restart shrink/expand: the Converse half.
//
// ConverseInitRescalable is the entry point of a program whose job may change
// width while it runs.

#include "converse_internal.h"

#if CMK_SHRINK_EXPAND

void ConverseInitRescalable(int argc, char **argv, CmiStartFn fn, int usched,
                            int initret) {
  if (initret)
    CmiAbort("ConverseInitRescalable: initret must be 0; the call must not "
             "return while the job runs");
  _Cmi_rescalable = true;
  ConverseInit(argc, argv, fn, usched, initret);
}

#else // !CMK_SHRINK_EXPAND

void ConverseInitRescalable(int argc, char **argv, CmiStartFn fn, int usched,
                            int initret) {
  ConverseInit(argc, argv, fn, usched, initret);
}

#endif // CMK_SHRINK_EXPAND
