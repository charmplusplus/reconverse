// Duplicate frees of messages (error-checking builds; see
// doc/internals/message-free-checks.md). Each case is one run:
//   double    a message freed twice on one PE: CmiFree aborts
//   nested    a nested message freed twice: CmiFree aborts, through the
//             enclosing block
//   handle    a freed message handed to CmiHandleMessage: it aborts
//   send      a freed message sent with CmiSyncSendAndFree: it aborts
//   cross_pe  messages allocated on one PE and freed on another, more of
//             them than a PE holds: no abort (every build)
// With +msg_free_history, the abort also prints the stack of the first free.
#include "converse.h"
#include <stdio.h>
#include <string.h>

struct Msg {
  char core[CmiMsgHeaderSizeBytes];
  int seq;
};

static int msg_idx, done_idx;
static const char *g_case;
static thread_local int g_received; // per PE: each PE is a thread
static const int kCrossMsgs = 2000; // above the default 64 held per PE

static Msg *newMsg(int handler) {
  Msg *m = (Msg *)CmiAlloc(sizeof(Msg));
  CmiSetHandler(m, handler);
  return m;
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
  if (++done == CmiNumPes() - 1) {
    CmiPrintf("msg_double_free cross_pe PASS\n");
    CmiExit(0);
  }
}

static void runCase() {
  if (!strcmp(g_case, "double")) {
    Msg *m = newMsg(msg_idx);
    msg_double_free_first_free(m);
    CmiFree(m);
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
  } else if (!strcmp(g_case, "handle")) {
    Msg *m = newMsg(msg_idx);
    msg_double_free_first_free(m);
    CmiHandleMessage(m);
  } else if (!strcmp(g_case, "send")) {
    Msg *m = newMsg(msg_idx);
    msg_double_free_first_free(m);
    CmiSyncSendAndFree(CmiMyPe(), sizeof(Msg), m);
  } else {
    CmiPrintf("msg_double_free: unknown case %s\n", g_case);
    CmiAbort("msg_double_free: unknown case");
  }
  CmiPrintf("msg_double_free %s FAIL: no abort\n", g_case);
  CmiExit(1);
}

static void moduleInit(int argc, char **argv) {
  msg_idx = CmiRegisterHandler(msgHandler);
  done_idx = CmiRegisterHandler(doneHandler);
  g_case = argc > 1 ? argv[1] : "";
  if (!strcmp(g_case, "cross_pe")) {
    if (CmiNumPes() < 2) {
      if (CmiMyPe() == 0) CmiPrintf("msg_double_free: cross_pe needs 2 PEs\n");
      CmiExit(1);
      return;
    }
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
