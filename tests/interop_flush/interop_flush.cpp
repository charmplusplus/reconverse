// Library (interop) mode: a process that leaves its scheduler pass first
// hands the network the sends its backend still holds.
//
// Three processes of one PE each, CharmLibInterOperate set, started with
// +lci_max_rdv_sends 1. Pass 1: PE 0 makes PE 1 spin for kSpin seconds (no
// network progress), sends it two messages above the backend's eager limit,
// and broadcasts the message that ends the pass. With one rendezvous send
// allowed in flight the first data message takes the place; the second waits
// in the backend's queue for PE 1, for the place or for PE 1 to answer, and
// depending on timing the broadcast's copy for PE 1 may wait behind it. PE 1
// ends its pass once it has both data messages and the broadcast. Back in
// main, every process sleeps kHold seconds without polling the network, as a
// program does that is inside MPI. In pass 2 PE 0 asks every PE to answer,
// and measures on its own steady clock how long after it started pass 2 each
// answer arrives.
//
// PASS: PE 1 got both messages intact, every PE had left pass 1 when it got
// the question, and every answer arrived within kHold/2 of the start of pass
// 2. A PE 0 that goes back to main with its queue unsent delivers nothing
// until it polls again in pass 2; PE 1 then leaves pass 1 only at that point
// and answers only after its own kHold sleep (or answers while still in pass
// 1).
#include "converse.h"
#include <chrono>
#include <stdio.h>
#include <stdlib.h>
#include <thread>

void StartInteropScheduler();
void StopInteropScheduler();

static const double kSpin = 2.0, kHold = 6.0;
static const int kBytes = 200000;  // above the eager limit of every backend
static int go_handler, block_handler, data_handler, stop_handler, tell_handler,
    reply_handler, exit_handler;

struct Msg {
  char core[CmiMsgHeaderSizeBytes];
  int src, seq;
  int received;
  int left;  // the PE had left pass 1
};

static int received = 0;
static bool stop_seen = false, ok = true;
static bool left_pass1 = false;
static std::chrono::steady_clock::time_point pass2_start;  // PE 0
static int replies = 0;

static unsigned char patternByte(int seq, size_t i) {
  return (unsigned char)((i * 131u + (size_t)seq * 17u + 7u) & 0xffu);
}

static Msg *newMsg(int handler, int bytes = sizeof(Msg)) {
  Msg *m = (Msg *)CmiAlloc(bytes);
  CmiSetHandler(m, handler);
  m->src = CmiMyPe();
  return m;
}

// PE 0
static void goHandler(void *msg) {
  CmiFree(msg);
  CmiSyncSendAndFree(1, sizeof(Msg), newMsg(block_handler));
  for (int seq = 0; seq < 2; seq++) {
    Msg *m = newMsg(data_handler, kBytes);
    m->seq = seq;
    char *p = (char *)m;
    for (size_t i = sizeof(Msg); i < (size_t)kBytes; i++)
      p[i] = (char)patternByte(seq, i);
    CmiSyncSendAndFree(1, kBytes, m);
  }
  CmiSyncBroadcastAllAndFree(sizeof(Msg), newMsg(stop_handler));
}

// PE 1: stop receiving for a while
static void blockHandler(void *msg) {
  CmiFree(msg);
  auto end = std::chrono::steady_clock::now() +
             std::chrono::duration<double>(kSpin);
  volatile unsigned long spin = 0;
  while (std::chrono::steady_clock::now() < end) spin = spin + 1;
}

static void leavePass1() {
  left_pass1 = true;
  StopInteropScheduler();
}

// PE 1
static void dataHandler(void *vmsg) {
  Msg *m = (Msg *)vmsg;
  const char *p = (const char *)m;
  for (size_t i = sizeof(Msg); i < (size_t)kBytes; i++)
    if ((unsigned char)p[i] != patternByte(m->seq, i))
      CmiAbort("interop_flush: message %d: byte %zu is wrong\n", m->seq, i);
  CmiFree(m);
  received++;
  if (received == 2 && stop_seen) leavePass1();
}

// every PE; PE 1 leaves once it also has its data
static void stopHandler(void *msg) {
  CmiFree(msg);
  stop_seen = true;
  if (CmiMyPe() != 1 || received == 2) leavePass1();
}

static void tellHandler(void *msg) {
  CmiFree(msg);
  Msg *m = newMsg(reply_handler);
  m->received = received;
  m->left = left_pass1;
  CmiSyncSendAndFree(0, sizeof(Msg), m);
}

// PE 0
static void replyHandler(void *vmsg) {
  Msg *m = (Msg *)vmsg;
  double waited = std::chrono::duration<double>(
                      std::chrono::steady_clock::now() - pass2_start).count();
  if (!m->left)
    CmiPrintf("interop_flush: PE %d was still in pass 1 when the pass 2 "
              "message reached it\n", m->src);
  else
    CmiPrintf("interop_flush: PE %d answered %.2f s after PE 0 started "
              "pass 2\n", m->src, waited);
  if (m->src == 1 && m->received != 2) ok = false;
  // a PE that left pass 1 before PE 0's sleep answers within milliseconds
  if (!m->left || waited >= kHold / 2) ok = false;
  CmiFree(m);
  if (++replies < CmiNumPes()) return;
  CmiPrintf("interop_flush: %s\n", ok ? "PASS" : "FAIL: a PE left pass 1 only "
            "after PE 0 polled the network again");
  CmiSyncBroadcastAllAndFree(sizeof(Msg), newMsg(exit_handler));
}

static void exitHandler(void *msg) {
  CmiFree(msg);
  ConverseExit(ok ? 0 : 1);
}

static void start(int, char **) {
  go_handler = CmiRegisterHandler(goHandler);
  block_handler = CmiRegisterHandler(blockHandler);
  data_handler = CmiRegisterHandler(dataHandler);
  stop_handler = CmiRegisterHandler(stopHandler);
  tell_handler = CmiRegisterHandler(tellHandler);
  reply_handler = CmiRegisterHandler(replyHandler);
  exit_handler = CmiRegisterHandler(exitHandler);
  if (CmiNumPes() != 3 || CmiNumNodes() != 3)
    CmiAbort("interop_flush needs 3 PEs in 3 processes: <launcher> -n 3 "
             "./reconverse_interop_flush +pe 3 +lci_max_rdv_sends 1\n");
  // every PE has its handlers before any sends
  CmiBarrier();
}

int main(int argc, char **argv) {
  CharmLibInterOperate = 1;
  ConverseInit(argc, argv, start, 1, 0);
  // pass 1
  if (CmiMyPe() == 0) CmiSyncSendAndFree(0, sizeof(Msg), newMsg(go_handler));
  StartInteropScheduler();
  // "inside MPI": no network progress
  std::this_thread::sleep_for(std::chrono::duration<double>(kHold));
  // pass 2
  if (CmiMyPe() == 0) {
    pass2_start = std::chrono::steady_clock::now();
    CmiSyncBroadcastAllAndFree(sizeof(Msg), newMsg(tell_handler));
  }
  StartInteropScheduler();
  return 1;  // not reached: exitHandler ends the process
}
