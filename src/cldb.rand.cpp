// Random placement: each seed goes to a random PE when it is created. One that
// falls in this process goes to the process's node queue, where any of its PEs
// may take it.

#include "converse_internal.h"
#include "cldb.h"

const char *CldGetStrategy(void) { return "rand"; }

void CldPlaceSeed(void *msg, int infofn) {
  int pe = (((CrnRand() + CmiMyPe()) & 0x7FFFFFFF) % CmiNumPes());
  if (CmiNodeOf(pe) == CmiMyNode()) {
    CldNodeEnqueue(CmiMyNode(), msg, infofn);
    return;
  }
  CldRelocatedMessages++;
  CldEnqueue(pe, msg, infofn);
}

void CldPlaceNodeSeed(void *msg, int infofn) {
  int node = (((CrnRand() + CmiMyNode()) & 0x7FFFFFFF) % CmiNumNodes());
  if (node != CmiMyNode())
    CldRelocatedMessages++;
  CldNodeEnqueue(node, msg, infofn);
}

void CldModuleInit(char **argv) { CldModuleGeneralInit(argv); }

// No queue of its own: seeds go to the scheduler's queues.
void *CldTakeSeed() { return nullptr; }
int CldSeedCount() { return 0; }
int CldSeedPollWeight() { return 0; }
void CldRescale() {}
void CldCallback(void) {}
