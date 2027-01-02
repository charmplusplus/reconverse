/* ipc_poolfull: what happens when a sender has used up the destination's
 * segment.
 *
 * A freed block goes back only to the PE that allocated it, and blocks never
 * return to the segment's unused space. So once that space is used up, a
 * sender with no freed block of the right size sends over the network, and
 * CmiIpcPoolFullSends counts it. This test makes that happen on purpose:
 *
 *  1. PE 0 sends a burst of BURST messages to the first PE of process 1,
 *     which holds every message, without freeing any, until the whole burst
 *     has arrived. The segment (++ipcpoolsize) holds far fewer, so some must
 *     go over the network. Every message of the burst either went through
 *     the pool or was counted as a full-segment send, and nothing is lost.
 *  2. The receiver frees the burst and reports. PE 0 sends a second burst:
 *     its freed blocks have come back to it, so exactly as many messages as
 *     in the first burst go through the pool again, and the rest are counted
 *     as full-segment sends again.
 *
 * Run with 2 processes, +ipc and a small ++ipcpoolsize; other PEs only wait.
 * If the two processes are on two hosts, it aborts (ctest label samehost).
 *
 * At exit, process 0 also checks the pool's teardown (exitCheck below).
 */
#include <converse.h>
#include <stdio.h>
#include <string.h>
#ifndef _WIN32  // built on Windows too, where its tests are not run
#include <errno.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>
#endif

#include <vector>

#define BURST 400
#define PAYLOAD 1000

struct DataMsg {
  CmiMessageHeader header;
  int round;
  int seq;
  char payload[PAYLOAD];
};

struct ReportMsg {
  CmiMessageHeader header;
  int round;
  long poolBytesUsed;   // CmiIpcPoolBytesUsed on the receiver
};

CpvDeclare(int, dataIdx);
CpvDeclare(int, reportIdx);
CpvDeclare(int, exitIdx);

// receiver (first PE of process 1)
static std::vector<DataMsg*> held;

// sender (PE 0): pool sends and full-segment sends of round 1
static long poolSent1;
static long full1;

static int receiverPe(void) { return CmiNodeFirst(1); }

#ifndef _WIN32
// The pool's teardown, checked at exit on process 0 once the pool is up: the
// runtime's exit function must have removed this process's segment name and
// left the segment mapped, since other PEs may still poll it
// (doc/internals/shared-memory-ipc.md, "Exit"). The runtime registers its
// exit function during setup, after this object was constructed, so it runs
// before this destructor in any build. A runtime static destructor (the form
// the teardown had before) also runs before it in a static-library build, as
// CI's is, because this file's statics are constructed first (link order);
// in a shared-library build the runtime's statics are destroyed after the
// program's, and this check sees nothing of such a destructor. It does not
// catch a manager freed at exit: reading freed memory does not crash.
static struct ExitCheck {
  bool armed = false;
  char name[64];  // as CMI_SHARED_FMT in src/cmishm.cpp
  ~ExitCheck() {
    if (!armed) return;
    // reads this process's segment: faults if the teardown unmapped it
    const size_t used = CmiIpcPoolBytesUsed();
    const int fd = shm_open(name, O_RDWR, 0);
    if (fd >= 0) {
      close(fd);
      shm_unlink(name);  // so that a failed run leaves nothing behind
      printf("ipc_poolfull: at exit, segment %s still has its name\n", name);
    } else if (errno == ENOENT) {
      printf("ipc_poolfull: at exit, the segment is mapped (%zu bytes in "
             "blocks) and its name is removed\n", used);
    } else {
      printf("ipc_poolfull: at exit, shm_open %s: %s\n", name,
             strerror(errno));
    }
    fflush(stdout);
  }
} exitCheck;
#endif

static char fill(int round, int seq, int i) {
  return (char)((round * 131 + seq * 31 + i) & 0xff);
}

static void exitHandler(void* msg) {
  CmiFree(msg);
  CsdExitScheduler();
}

static void exitAll(void) {
  auto* m = (CmiMessageHeader*)CmiAlloc(sizeof(CmiMessageHeader));
  CmiSetHandler(m, CpvAccess(exitIdx));
  CmiSyncBroadcastAllAndFree(sizeof(CmiMessageHeader), m);
}

// sends one burst and returns (pool sends, full-segment sends) during it
static void sendBurst(int round, long* poolSent, long* full) {
  const long sentBefore = CmiIpcMessagesSent();
  const long fullBefore = CmiIpcPoolFullSends();
  for (int seq = 0; seq < BURST; seq++) {
    auto* m = (DataMsg*)CmiAlloc(sizeof(DataMsg));
    CmiSetHandler(m, CpvAccess(dataIdx));
    m->round = round;
    m->seq = seq;
    for (int i = 0; i < PAYLOAD; i++) m->payload[i] = fill(round, seq, i);
    CmiSyncSendAndFree(receiverPe(), sizeof(DataMsg), m);
  }
  *poolSent = CmiIpcMessagesSent() - sentBefore;
  *full = CmiIpcPoolFullSends() - fullBefore;
  CmiPrintf("ipc_poolfull: round %d: %ld of %d messages through the pool, "
            "%ld over the network because the segment was full\n",
            round, *poolSent, BURST, *full);
  if (*poolSent + *full != BURST)
    CmiAbort("ipc_poolfull: round %d: %ld pool sends and %ld full-segment "
             "sends do not add up to the burst of %d",
             round, *poolSent, *full, BURST);
  if (*full == 0)
    CmiAbort("ipc_poolfull: round %d: the segment never filled; raise BURST "
             "or lower ++ipcpoolsize", round);
}

static void dataHandler(void* vmsg) {
  auto* m = (DataMsg*)vmsg;
  for (int i = 0; i < PAYLOAD; i++)
    if (m->payload[i] != fill(m->round, m->seq, i))
      CmiAbort("ipc_poolfull: round %d message %d corrupted at byte %d",
               m->round, m->seq, i);
  held.push_back(m);
  if ((int)held.size() < BURST) return;
  // the whole burst is here: free it, which returns the pool blocks to PE 0
  const int round = m->round;
  std::vector<char> seen(BURST, 0);
  for (auto* h : held) {
    if (h->round != round || h->seq < 0 || h->seq >= BURST || seen[h->seq]++)
      CmiAbort("ipc_poolfull: unexpected or duplicate message (round %d, "
               "seq %d)", h->round, h->seq);
    CmiFree(h);
  }
  held.clear();
  auto* r = (ReportMsg*)CmiAlloc(sizeof(ReportMsg));
  CmiSetHandler(r, CpvAccess(reportIdx));
  r->round = round;
  r->poolBytesUsed = (long)CmiIpcPoolBytesUsed();
  CmiSyncSendAndFree(0, sizeof(ReportMsg), r);
}

static void reportHandler(void* vmsg) {
  auto* r = (ReportMsg*)vmsg;
  const int round = r->round;
  CmiPrintf("ipc_poolfull: round %d delivered; %ld bytes of process 1's "
            "segment are in blocks\n", round, r->poolBytesUsed);
  if (r->poolBytesUsed <= 0)
    CmiAbort("ipc_poolfull: process 1 reports no segment space in use");
  CmiFree(r);
  if (round == 1) {
    long poolSent2, full2;
    sendBurst(2, &poolSent2, &full2);
    // the blocks of round 1 came back to PE 0, and only to PE 0
    if (poolSent2 != poolSent1)
      CmiAbort("ipc_poolfull: round 2 put %ld messages through the pool, "
               "round 1 put %ld; PE 0's freed blocks did not all come back",
               poolSent2, poolSent1);
  } else {
    CmiPrintf("ipc_poolfull: passed\n");
    exitAll();
  }
}

static void mymain(int argc, char** argv) {
  CpvInitialize(int, dataIdx);
  CpvInitialize(int, reportIdx);
  CpvInitialize(int, exitIdx);
  CpvAccess(dataIdx) = CmiRegisterHandler(dataHandler);
  CpvAccess(reportIdx) = CmiRegisterHandler(reportHandler);
  CpvAccess(exitIdx) = CmiRegisterHandler(exitHandler);
  if (CmiNumNodes() != 2)
    CmiAbort("ipc_poolfull: run with exactly 2 processes (got %d)",
             CmiNumNodes());
  CmiBarrier();
  if (CmiMyPe() != 0) return;
  if (!CmiIpcEnabled()) {
    // nothing to fill: the pool is off (no +ipc)
    CmiPrintf("ipc_poolfull: pool not in use, nothing to test\n");
    exitAll();
    return;
  }
  // the pool is up, but process 1 is on another host and never uses it
  if (CmiIpcNumPeers() < CmiNumNodes())
    CmiAbort("ipc_poolfull +ipc: "
             "this test needs all its processes on one host (shared memory); "
             "run them on one node, or exclude such tests with ctest -LE "
             "samehost");
  if (sizeof(DataMsg) > CmiRecommendedIpcBlockCutoff())
    CmiAbort("ipc_poolfull: messages of %zu bytes exceed the cutoff %zu",
             sizeof(DataMsg), CmiRecommendedIpcBlockCutoff());
#ifndef _WIN32
  // process 0 is its host's first process, whose pid names every segment
  snprintf(exitCheck.name, sizeof(exitCheck.name), "cmi_pid%lu_node%d_shared_",
           (unsigned long)getpid(), CmiMyNode());
  exitCheck.armed = true;
#endif
  sendBurst(1, &poolSent1, &full1);
}

int main(int argc, char** argv) {
  ConverseInit(argc, argv, (CmiStartFn)mymain);
  return 0;
}
