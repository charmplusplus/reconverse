// Duplicate frees of messages (error-checking builds; see
// doc/internals/message-free-checks.md). Each case is one run.
// Cases that end in CmiAbort (error-checking builds):
//   double           a message freed twice on one PE
//   double_realloc   freed, 8 messages of its size allocated and kept, freed
//                    again: the held block was not reused
//   double_window    freed, 62 others allocated and freed, one more
//                    allocated and kept, freed again
//   nested           a nested message freed twice, through its enclosing block
//   send             a freed message sent with CmiSyncSendAndFree
//   double_cross     PE 1 frees a message, PE 0 frees it again (+pe 2)
//   persistent       PE 1 frees a message from a persistent channel twice
//   ipc              PE 1 frees a message from the IPC pool twice (2
//                    processes, +ipc)
//   send_remote_free PE 0 sends a message to another process, then frees it
// Cases that must not abort (every build):
//   cross_pe         messages allocated on PE 0 and freed on others, more of
//                    them than a PE holds
//   reference        CmiReference, then two frees
//   thread_resume    a thread that yields many times: the scheduler hands
//                    CmiHandleMessage a resume token not from CmiAlloc
// With +msg_free_history, an abort also prints the stack of the first free.
#include "converse.h"
#include <stdio.h>
#include <string.h>

struct Msg {
  char core[CmiMsgHeaderSizeBytes];
  int seq;
};

struct PtrMsg {
  char core[CmiMsgHeaderSizeBytes];
  void *ptr;
};

static int msg_idx, done_idx, cross_recv_idx, cross_reply_idx, twice_idx;
static const char *g_case;
static thread_local int g_received; // per PE: each PE is a thread
static const int kCrossMsgs = 2000; // above the default 64 held per PE

static Msg *newMsg(int handler) {
  Msg *m = (Msg *)CmiAlloc(sizeof(Msg));
  CmiSetHandler(m, handler);
  return m;
}

static void fail(const char *why) {
  CmiPrintf("msg_double_free %s FAIL: %s\n", g_case, why);
  CmiAbort("msg_double_free: FAIL");
}

static void pass() {
  CmiPrintf("msg_double_free %s PASS\n", g_case);
  CmiExit(0);
}

// Not static, not inlined and not a tail call, so that the stack printed
// with +msg_free_history names it.
#ifdef _MSC_VER
#define TEST_NOINLINE __declspec(noinline)
#else
#define TEST_NOINLINE __attribute__((noinline))
#endif
static volatile int g_firstFrees;
extern "C" TEST_NOINLINE void msg_double_free_first_free(void *m) {
  CmiFree(m);
  g_firstFrees = g_firstFrees + 1;
}

static void msgHandler(void *msg) {
  CmiFree(msg); // allocated on the other PE
  if (++g_received == kCrossMsgs)
    CmiSyncSendAndFree(0, sizeof(Msg), newMsg(done_idx));
}

static void doneHandler(void *msg) {
  CmiFree(msg);
  static int done = 0; // PE 0 only
  if (++done == CmiNumPes() - 1) pass();
}

// double_cross, on PE 1: frees the copy CmiSyncSend made, and tells PE 0
// where it was
static void crossRecvHandler(void *msg) {
  CmiFree(msg);
  PtrMsg *r = (PtrMsg *)CmiAlloc(sizeof(PtrMsg));
  CmiSetHandler(r, cross_reply_idx);
  r->ptr = msg;
  CmiSyncSendAndFree(0, sizeof(PtrMsg), r);
}

// double_cross, on PE 0
static void crossReplyHandler(void *msg) {
  void *freed = ((PtrMsg *)msg)->ptr;
  CmiFree(msg);
  CmiFree(freed);
  fail("no abort");
}

// persistent and ipc, on the receiving PE
static void twiceHandler(void *msg) {
  if (!strcmp(g_case, "ipc")) {
    CmiIpcManager *manager = CsvAccess(coreIpcManager_);
    if (manager == nullptr ||
        CmiIsIpcBlock(manager, BLKSTART(msg), CmiMyNode()) == nullptr)
      fail("the message did not come through the IPC pool");
  }
  msg_double_free_first_free(msg);
  CmiFree(msg);
  fail("no abort");
}

static void threadBody(void *) {
  for (int i = 0; i < 10000; i++) CthYield();
  pass();
}

// Cases run on PE 0 alone.
static void runCase() {
  if (!strcmp(g_case, "double")) {
    Msg *m = newMsg(msg_idx);
    msg_double_free_first_free(m);
    CmiFree(m);
  } else if (!strcmp(g_case, "double_realloc")) {
    Msg *m = newMsg(msg_idx);
    msg_double_free_first_free(m);
    Msg *kept[8];
    for (Msg *&k : kept) k = newMsg(msg_idx);
    CmiFree(m);
    (void)kept;
  } else if (!strcmp(g_case, "double_window")) {
    Msg *m = newMsg(msg_idx);
    msg_double_free_first_free(m);
    for (int i = 0; i < 62; i++) CmiFree(newMsg(msg_idx));
    // the 63 blocks freed so far are all held, so this one is not m's
    Msg *kept = newMsg(msg_idx);
    CmiFree(m);
    (void)kept;
  } else if (!strcmp(g_case, "nested")) {
    // A message inside another: its reference count is the (negative) offset
    // to the enclosing block, which holds the count for both.
    const int off = 128;
    char *outer = (char *)CmiAlloc(off + sizeof(Msg));
    char *inner = outer + off;
    BLKSTART(inner)->setRef((int)(outer - inner));
    SIZEFIELD(inner) = sizeof(Msg);
    CmiReference(inner);
    CmiFree(outer);
    msg_double_free_first_free(inner); // the last reference
    CmiFree(inner);
  } else if (!strcmp(g_case, "send")) {
    Msg *m = newMsg(msg_idx);
    msg_double_free_first_free(m);
    CmiSyncSendAndFree(CmiMyPe(), sizeof(Msg), m);
  } else if (!strcmp(g_case, "double_cross")) {
    Msg *m = newMsg(cross_recv_idx);
    CmiSyncSend(1, sizeof(Msg), m); // PE 1 gets a copy
    CmiFree(m);
    return; // crossReplyHandler ends the run
  } else if (!strcmp(g_case, "persistent")) {
    PersistentHandle h = CmiCreatePersistent(1, 256);
    CmiSendPersistentMsg(h, sizeof(Msg), newMsg(twice_idx));
    return;
  } else if (!strcmp(g_case, "ipc")) {
    CmiSyncSendAndFree(CmiNumPes() - 1, sizeof(Msg), newMsg(twice_idx));
    return;
  } else if (!strcmp(g_case, "send_remote_free")) {
    Msg *m = newMsg(msg_idx);
    CmiSyncSendAndFree(CmiNumPes() - 1, sizeof(Msg), m);
    CmiFree(m);
    // the send's completion may free it later
    return;
  } else if (!strcmp(g_case, "reference")) {
    Msg *m = newMsg(msg_idx);
    CmiReference(m);
    CmiFree(m);
    CmiFree(m);
    pass();
    return;
  } else if (!strcmp(g_case, "thread_resume")) {
    CthAwaken(CthCreate(threadBody, nullptr, 0));
    return;
  } else {
    fail("unknown case");
  }
  fail("no abort");
}

static void moduleInit(int argc, char **argv) {
  msg_idx = CmiRegisterHandler(msgHandler);
  done_idx = CmiRegisterHandler(doneHandler);
  cross_recv_idx = CmiRegisterHandler(crossRecvHandler);
  cross_reply_idx = CmiRegisterHandler(crossReplyHandler);
  twice_idx = CmiRegisterHandler(twiceHandler);
  g_case = argc > 1 ? argv[1] : "";
  const bool twoPes = !strcmp(g_case, "cross_pe") ||
                      !strcmp(g_case, "double_cross") ||
                      !strcmp(g_case, "persistent") || !strcmp(g_case, "ipc") ||
                      !strcmp(g_case, "send_remote_free");
  if (twoPes && CmiNumPes() < 2) {
    if (CmiMyPe() == 0) CmiPrintf("msg_double_free: %s needs 2 PEs\n", g_case);
    CmiExit(1);
    return;
  }
  if (!strcmp(g_case, "cross_pe")) {
    // PEs 1.. each receive kCrossMsgs messages that PE 0 allocated, and
    // free them
    if (CmiMyPe() == 0)
      for (int pe = 1; pe < CmiNumPes(); pe++)
        for (int i = 0; i < kCrossMsgs; i++) {
          Msg *m = newMsg(msg_idx);
          m->seq = i;
          CmiSyncSendAndFree(pe, sizeof(Msg), m);
        }
    return;
  }
  if (CmiMyPe() == 0) runCase();
}

int main(int argc, char **argv) {
  ConverseInit(argc, argv, moduleInit, 0, 0);
  return 0;
}
