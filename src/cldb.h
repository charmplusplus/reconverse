#pragma once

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
// Registers the handlers of the functions in cldb.cpp. Every strategy's
// CldModuleInit calls it first.
void CldModuleGeneralInit(char **);

// Places a seed on a random PE (in a random process), in its scheduler's queues.
void CldPlaceRandom(void *msg, int infofn);
void CldPlaceNodeRandom(void *msg, int infofn);
// Whether the message asks for a queueing strategy with priorities.
bool CldHasPriority(void *msg, int infofn);

// ---------------------------------------------------------------------------
// What a strategy (cldb.<strategy>.cpp) provides, besides CldGetStrategy.
// cldb.cpp has the CldEnqueue family for messages with a given destination.
// ---------------------------------------------------------------------------

// Set up this PE. Runs before the PE's slot table is built.
void CldModuleInit(char **argv);

// Take over a message that may run on any PE (CldEnqueue with CLD_ANYWHERE) or
// in any process (CldNodeEnqueue with CLD_ANYWHERE). Called on a PE's thread.
void CldPlaceSeed(void *msg, int infofn);
void CldPlaceNodeSeed(void *msg, int infofn);

// A strategy with a queue of its own is polled by the scheduler like the other
// message sources (scheduler_take.h): CldTakeSeed removes one seed and returns
// it, or returns nullptr. A strategy can do its balancing there: a scheduler
// that finds no other work calls it, also when it is empty. A PE that has other
// work reaches it less often (doc/internals/seed-balancing.md).
void *CldTakeSeed();

// Seeds waiting in this PE's queue: work of its own, for the scheduler.
int CldSeedCount();

// Weight of CldTakeSeed in the default scheduler's slot table; 0 if the
// strategy has no queue, and then the table has no slot for it.
int CldSeedPollWeight();

// The number of PEs or this PE's number changed (no-restart rescale).
void CldRescale();

// This PE is about to exit: print statistics if they were asked for.
void CldCallback();
