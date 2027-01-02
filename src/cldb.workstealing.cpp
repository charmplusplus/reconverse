// Work stealing by Ritvik Rao (branch seed-balancer, 19754fd), moved to the
// strategy interface of cldb.h without changing its protocol, for comparison
// runs. A seed stays on its PE as a token in the scheduler's queue. A PE that
// stays idle asks one random PE for a seed, one request at a time; that PE
// sends its oldest seed, or a refusal, and the idle PE asks again.

#include "converse_internal.h"
#include "cldb.h"

namespace {

// A token is itself a message, so the scheduler runs it like any other. Its
// seed is null once stolen.
struct Token {
  char header[CmiMsgHeaderSizeBytes];
  char *seed;
  Token *pred, *succ;
};

struct Request {
  char header[CmiMsgHeaderSizeBytes];
  int pe;
};

thread_local Token sentinel;  // not a message: CldModuleInit runs before CmiAlloc works
thread_local Token *ring;     // = &sentinel; ring->succ is the oldest
thread_local int tokens;
thread_local bool stealing;
thread_local int tokenHandler, stolenHandler, askHandler, refusedHandler;

void unlink(Token *t) {
  t->pred->succ = t->succ;
  t->succ->pred = t->pred;
  --tokens;
}

void putToken(char *seed) {
  Token *t = (Token *)CmiAlloc(sizeof(Token));
  t->seed = seed;
  t->pred = ring->pred;
  t->succ = ring;
  t->pred->succ = t->succ->pred = t;
  ++tokens;
  CmiSetHandler(t, tokenHandler);
  int len, queueing, priobits;
  unsigned int *prioptr;
  CldPackFn pfn;
  CldInfoFn ifn = (CldInfoFn)CmiHandlerToFunction(CmiGetInfo(seed));
  ifn(seed, &pfn, &len, &queueing, &priobits, &prioptr);
  CsdEnqueueGeneral(t, queueing, priobits, prioptr);
}

void runToken(void *v) {
  Token *t = (Token *)v;
  char *seed = t->seed;
  if (seed) unlink(t);
  CmiFree(t);
  if (seed) CmiHandleMessage(seed);
  stealing = false;
}

void stolenArrived(void *seed) {
  CldRestoreHandler((char *)seed);
  putToken((char *)seed);
}

void refused(void *msg) {
  CmiFree(msg);
  stealing = false;
}

void sendRequest(int pe, int handler) {
  Request *r = (Request *)CmiAlloc(sizeof(Request));
  r->pe = CmiMyPe();
  CmiSetHandler(r, handler);
  CmiSyncSendAndFree(pe, sizeof(Request), (char *)r);
}

void asked(void *msg) {
  int pe = ((Request *)msg)->pe;
  CmiFree(msg);
  Token *t = ring->succ;
  if (t == ring) {
    sendRequest(pe, refusedHandler);
    return;
  }
  unlink(t);
  void *seed = t->seed;
  t->seed = nullptr;
  int len, queueing, priobits;
  unsigned int *prioptr;
  CldPackFn pfn;
  CldInfoFn ifn = (CldInfoFn)CmiHandlerToFunction(CmiGetInfo(seed));
  ifn(seed, &pfn, &len, &queueing, &priobits, &prioptr);
  if (pfn && CmiNodeOf(pe) != CmiMyNode()) {
    pfn(&seed);
    ifn(seed, &pfn, &len, &queueing, &priobits, &prioptr);
  }
  CldSwitchHandler((char *)seed, stolenHandler);
  CldRelocatedMessages++;
  CmiSyncSendAndFree(pe, len, seed);
}

void stillIdle(void *) {
  if (stealing || CmiNumPes() <= 1) return;
  int victim;
  do {
    victim = ((CrnRand() + CmiMyPe()) & 0x7FFFFFFF) % CmiNumPes();
  } while (victim == CmiMyPe());
  sendRequest(victim, askHandler);
  stealing = true;
}

}  // namespace

const char *CldGetStrategy(void) { return "workstealing"; }

void CldPlaceSeed(void *msg, int infofn) {
  int len, queueing, priobits;
  unsigned int *prioptr;
  CldPackFn pfn;
  ((CldInfoFn)CmiHandlerToFunction(infofn))(msg, &pfn, &len, &queueing, &priobits, &prioptr);
  if (pfn && CmiNumNodes() > 1) pfn(&msg);
  CmiSetInfo(msg, infofn);
  putToken((char *)msg);
}
void CldPlaceNodeSeed(void *msg, int infofn) { CldNodeEnqueue(CmiMyNode(), msg, infofn); }

void CldModuleInit(char **argv) {
  CldModuleGeneralInit(argv);
  tokenHandler = CmiRegisterHandler((CmiHandler)runToken);
  stolenHandler = CmiRegisterHandler((CmiHandler)stolenArrived);
  askHandler = CmiRegisterHandler((CmiHandler)asked);
  refusedHandler = CmiRegisterHandler((CmiHandler)refused);
  ring = &sentinel;
  ring->pred = ring->succ = ring;
  ring->seed = nullptr;
  CcdCallOnConditionKeep(CcdPROCESSOR_STILL_IDLE, (CcdCondFn)stillIdle, nullptr);
}

// The tokens wait in the scheduler's queue, not in a queue of this file.
void *CldTakeSeed() { return nullptr; }
int CldSeedCount() { return 0; }
int CldSeedPollWeight() { return 0; }
void CldRescale() {}
void CldCallback(void) {}
