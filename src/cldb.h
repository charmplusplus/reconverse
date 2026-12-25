#include "converse.h"
#include <stdio.h>
#include <thread>

#define MAXMSGBFRSIZE 100000

CpvExtern(int, CldHandlerIndex);
extern thread_local int CldNodeHandlerIndex;
extern thread_local int CldBalanceHandlerIndex;
extern thread_local int CldRelocatedMessages;
extern thread_local int CldLoadBalanceMessages;
extern thread_local int CldMessageChunks;

void CldRestoreHandler(char *);
void CldSwitchHandler(char *, int);
void CldModuleGeneralInit(char **);
// void seedBalancerExit(void);

// ---------------------------------------------------------------------------
// What a strategy (cldb.<strategy>.cpp) provides besides the CldEnqueue family
// ---------------------------------------------------------------------------

// Set up this PE. Runs before the PE's slot table is built.
void CldModuleInit(char **argv);

// A strategy with a queue of its own is polled by the scheduler like the other
// message sources (scheduler_take.h): CldTakeSeed removes one seed and returns
// it, or returns nullptr. Every scheduler loop calls it, also when it is
// empty, so a strategy can do its balancing there.
void *CldTakeSeed();

// Weight of CldTakeSeed in the default scheduler's slot table; 0 if the
// strategy has no queue, and then the table has no slot for it.
int CldSeedPollWeight();

// The number of PEs or this PE's number changed (no-restart rescale).
void CldRescale();

// This PE is about to exit: print statistics if they were asked for.
void CldCallback();
