
#include "converse_internal.h"
#include <stdlib.h>
// #include "queueing.h"
#include "cldb.h"
#include <math.h>

typedef char *BitVector;

CpvDeclare(int, CldHandlerIndex);
/*
CpvDeclare(int, CldNodeHandlerIndex);
CpvDeclare(BitVector, CldPEBitVector);
CpvDeclare(int, CldBalanceHandlerIndex);

CpvDeclare(int, CldRelocatedMessages);
CpvDeclare(int, CldLoadBalanceMessages);
CpvDeclare(int, CldMessageChunks);
CpvDeclare(int, CldLoadNotify);

CpvDeclare(CmiNodeLock, cldLock);
*/

thread_local int CldHandlerIndex;
thread_local int CldNodeHandlerIndex;
thread_local int CldBalanceHandlerIndex;
thread_local int CldRelocatedMessages;
thread_local int CldLoadBalanceMessages;
thread_local int CldMessageChunks;

static char s_lbtopo_default[] = "torus_nd_5";
extern char *_lbtopo;
char *_lbtopo = s_lbtopo_default;

/* Estimator stuff.  Of any use? */
/*
CpvStaticDeclare(CldEstimatorTable, _estfns);
*/
void CldRegisterEstimator(CldEstimator fn) {
  /*CpvAccess(_estfns).fns[CpvAccess(_estfns).count++] = fn;*/
}

/*
int CldEstimate(void)
{
  CldEstimatorTable *estab = &(CpvAccess(_estfns));
  int i, load=0;
  for(i=0; i<estab->count; i++)
    load += (*(estab->fns[i]))();
  return load;
}

static int CsdEstimator(void)
{
  return CsdLength();
}
*/

int CldRegisterInfoFn(CldInfoFn fn) {
  return CmiRegisterHandler((CmiHandler)fn);
}

int CldRegisterPackFn(CldPackFn fn) {
  return CmiRegisterHandler((CmiHandler)fn);
}

/* CldSwitchHandler takes a message and a new handler number.  It
 * changes the handler number to the new handler number and move the
 * old to the Xhandler part of the header.  When the message gets
 * handled, the handler should call CldRestoreHandler to put the old
 * handler back.
 *
 * CldPutToken puts a message in the scheduler queue in such a way
 * that it can be retreived from the queue.  Once the message gets
 * handled, it can no longer be retreived.  CldGetToken removes a
 * message that was placed in the scheduler queue in this way.
 * CldCountTokens tells you how many tokens are currently retreivable.
 */

void CldSwitchHandler(char *cmsg, int handler) {
  CmiSetXHandler(cmsg, CmiGetHandler(cmsg)); // probably get rid of this in
                                             // charm
  CmiSetHandler(cmsg, handler);
}

void CldRestoreHandler(char *cmsg) {
  CmiSetHandler(cmsg, CmiGetXHandler(cmsg));
}

// ---------------------------------------------------------------------------
// Messages with a given destination: the same for every strategy
// ---------------------------------------------------------------------------

static void CldHandler(char *msg) {
  int len, queueing, priobits;
  unsigned int *prioptr;
  CldInfoFn ifn;
  CldPackFn pfn;
  CldRestoreHandler((char *)msg);
  ifn = (CldInfoFn)CmiHandlerToFunction(CmiGetInfo(msg));
  ifn(msg, &pfn, &len, &queueing, &priobits, &prioptr);
  CsdEnqueueGeneral(msg, queueing, priobits, prioptr);
}

static void CldNodeHandler(char *msg) {
  int len, queueing, priobits;
  unsigned int *prioptr;
  CldInfoFn ifn;
  CldPackFn pfn;
  CldRestoreHandler(msg);
  ifn = (CldInfoFn)CmiHandlerToFunction(CmiGetInfo(msg));
  ifn(msg, &pfn, &len, &queueing, &priobits, &prioptr);
  // CsdNodeEnqueueGeneral(msg, queueing, priobits, prioptr);
  CmiGetNodeQueue()->push(msg); // use priority queue when we add priority queue
}

void CldEnqueueGroup(CmiGroup grp, void *msg, int infofn) {
  int len, queueing, priobits;
  unsigned int *prioptr;
  CldInfoFn ifn = (CldInfoFn)CmiHandlerToFunction(infofn);
  CldPackFn pfn;
  ifn(msg, &pfn, &len, &queueing, &priobits, &prioptr);
  if (pfn) {
    pfn(&msg);
    ifn(msg, &pfn, &len, &queueing, &priobits, &prioptr);
  }
  CldSwitchHandler((char *)msg, CpvAccess(CldHandlerIndex));
  CmiSetInfo(msg, infofn);

  CmiSyncMulticastAndFree(grp, len, msg);
}

void CldEnqueueWithinNode(void *msg, int infofn) {
  int len, queueing, priobits;
  unsigned int *prioptr;
  CldPackFn pfn;
  CldInfoFn ifn = (CldInfoFn)CmiHandlerToFunction(infofn);
  ifn(msg, &pfn, &len, &queueing, &priobits, &prioptr);

  // If message is NOKEEP, do not pack it since its pointer is just going to
  // be shared with the other PEs on this node.
  if (pfn && !CmiMsgIsNokeep(msg)) {
    pfn(&msg);
    ifn(msg, &pfn, &len, &queueing, &priobits, &prioptr);
  }
  CldSwitchHandler((char *)msg, CpvAccess(CldHandlerIndex));
  CmiSetInfo(msg, infofn);

  CmiWithinNodeBroadcast(len, (char *)msg);
}

void CldEnqueueMulti(int npes, const int *pes, void *msg, int infofn) {
  int len, queueing, priobits;
  unsigned int *prioptr;
  CldInfoFn ifn = (CldInfoFn)CmiHandlerToFunction(infofn);
  CldPackFn pfn;
  ifn(msg, &pfn, &len, &queueing, &priobits, &prioptr);
  if (pfn) {
    pfn(&msg);
    ifn(msg, &pfn, &len, &queueing, &priobits, &prioptr);
  }
  CldSwitchHandler((char *)msg, CpvAccess(CldHandlerIndex));
  CmiSetInfo(msg, infofn);

  CmiSyncListSendAndFree(npes, pes, len, msg);
}

void CldEnqueue(int pe, void *msg, int infofn) {
  if (pe == CLD_ANYWHERE) {
    CldPlaceSeed(msg, infofn);
    return;
  }
  int len, queueing, priobits;
  unsigned int *prioptr;
  CldInfoFn ifn;
  CldPackFn pfn;
  ifn = (CldInfoFn)CmiHandlerToFunction(infofn);
  if (pe == CmiMyPe() && !CmiImmIsRunning()) {
    ifn(msg, &pfn, &len, &queueing, &priobits, &prioptr);
    /* CsdEnqueueGeneral is not thread or SIGIO safe */
    // CmiPrintf("   myself processor %d ==> %d, length=%d Timer:%f , priori=%d
    // \n", CmiMyPe(), pe, len, CmiWallTimer(), *prioptr);
    CsdEnqueueGeneral(msg, queueing, priobits, prioptr);
  } else {
    ifn(msg, &pfn, &len, &queueing, &priobits, &prioptr);
    if (pfn && CmiNodeOf(pe) != CmiMyNode()) {
      pfn(&msg);
      ifn(msg, &pfn, &len, &queueing, &priobits, &prioptr);
    }
    CldSwitchHandler((char *)msg, CpvAccess(CldHandlerIndex));
    CmiSetInfo(msg, infofn);
    if (pe == CLD_BROADCAST) {
      CmiSyncBroadcastAndFree(len, msg);
    } else if (pe == CLD_BROADCAST_ALL) {
      CmiSyncBroadcastAllAndFree(len, msg);
    } else {
      // CmiPrintf("   processor %d ==> %d, length=%d Timer:%f , priori=%d \n",
      // CmiMyPe(), pe, len, CmiWallTimer(), *prioptr);
      CmiSyncSendAndFree(pe, len, msg);
    }
  }
}

void CldNodeEnqueue(int node, void *msg, int infofn) {
  if (node == CLD_ANYWHERE) {
    CldPlaceNodeSeed(msg, infofn);
    return;
  }
  int len, queueing, priobits;
  unsigned int *prioptr;
  CldInfoFn ifn = (CldInfoFn)CmiHandlerToFunction(infofn);
  CldPackFn pfn;
  if (node == CmiMyNode() && !CmiImmIsRunning()) {
    ifn(msg, &pfn, &len, &queueing, &priobits, &prioptr);
    CsdNodeEnqueueGeneral(msg, queueing, priobits, prioptr);
  } else {
    ifn(msg, &pfn, &len, &queueing, &priobits, &prioptr);
    if (pfn) {
      pfn(&msg);
      ifn(msg, &pfn, &len, &queueing, &priobits, &prioptr);
    }
    CldSwitchHandler((char *)msg, CldNodeHandlerIndex);
    CmiSetInfo(msg, infofn);
    if (node == CLD_BROADCAST) {
      CmiSyncNodeBroadcastAndFree(len, msg);
    } else if (node == CLD_BROADCAST_ALL) {
      CmiSyncNodeBroadcastAllAndFree(len, msg);
    } else
      CmiSyncNodeSendAndFree(node, len, msg);
  }
}

// Random placement. A seed that falls in this process goes to its node queue,
// one for another PE to that PE's scheduler queue; both keep priorities. (A
// seed of CldPlaceNodeRandom loses its priority if it goes to another process:
// see CldNodeHandler.)
void CldPlaceRandom(void *msg, int infofn) {
  int pe = (((CrnRand() + CmiMyPe()) & 0x7FFFFFFF) % CmiNumPes());
  if (CmiNodeOf(pe) == CmiMyNode()) {
    CldNodeEnqueue(CmiMyNode(), msg, infofn);
    return;
  }
  CldRelocatedMessages++;
  CldEnqueue(pe, msg, infofn);
}

void CldPlaceNodeRandom(void *msg, int infofn) {
  int node = (((CrnRand() + CmiMyNode()) & 0x7FFFFFFF) % CmiNumNodes());
  if (node != CmiMyNode())
    CldRelocatedMessages++;
  CldNodeEnqueue(node, msg, infofn);
}

bool CldHasPriority(void *msg, int infofn) {
  int len, queueing, priobits;
  unsigned int *prioptr;
  CldPackFn pfn;
  ((CldInfoFn)CmiHandlerToFunction(infofn))(msg, &pfn, &len, &queueing, &priobits, &prioptr);
  return queueing != CQS_QUEUEING_FIFO && queueing != CQS_QUEUEING_LIFO;
}

void CldModuleGeneralInit(char **argv) {
  CpvInitialize(int, CldHandlerIndex);
  CpvAccess(CldHandlerIndex) = CmiRegisterHandler((CmiHandler)CldHandler);
  CldNodeHandlerIndex = CmiRegisterHandler((CmiHandler)CldNodeHandler);
  CldRelocatedMessages = 0;
  CldLoadBalanceMessages = 0;
  CldMessageChunks = 0;
}
