// A tree of messages enqueued with CLD_ANYWHERE, as a divide-and-conquer
// program makes them. PE 0 enqueues the root; each node of the tree enqueues
// two children until the depth is reached. Checked at the end:
//  - every node of the tree ran exactly once (each has its own number, and
//    the PEs' bitmaps are summed);
//  - its data arrived intact, for sizes from a few bytes to several KB;
//  - a message that reached another process, or was copied, had been packed: it
//    holds a pointer to itself, as an unpacked Charm++ envelope holds pointers,
//    and is unusable elsewhere until packed;
//  - the balancer moved work: with several PEs, some node ran on a PE other
//    than PE 0.
#include "converse.h"
#include <cstdlib>
#include <cstring>
#include <vector>

struct Seed {
  CmiMessageHeader header;
  Seed *self; // null when packed
  int id;     // root 1, children 2*id and 2*id+1
  int depth;
  int bytes; // of data[]
  unsigned char data[1];
};

struct Report {
  CmiMessageHeader header;
  int pe;
  long ran;
  unsigned char count[1]; // per id
};

static int treeDepth = 12;
static int nodes; // 2^(depth+1) - 1

CpvDeclare(int, seedIdx);
CpvDeclare(int, infoIdx);
CpvDeclare(int, doneIdx);
CpvDeclare(int, askIdx);
CpvDeclare(int, reportIdx);
CpvDeclare(int, exitIdx);
static thread_local std::vector<unsigned char> ranHere;
static thread_local long ran = 0;
// PE 0 only
static int leavesDone = 0, reports = 0;
static long total = 0, elsewhere = 0;
static std::vector<int> counts;

static void pack_fn(void *vmsgptr) { (*(Seed **)vmsgptr)->self = nullptr; }

static void info_fn(void *vmsg, CldPackFn *pfn, int *len, int *queueing,
                    int *priobits, unsigned int **prioptr) {
  static unsigned int prio = 0;
  *pfn = (CldPackFn)pack_fn;
  *len = (int)sizeof(Seed) + ((Seed *)vmsg)->bytes;
  *queueing = CQS_QUEUEING_FIFO;
  *priobits = 0;
  *prioptr = &prio;
}

static void spawn(int id, int depth) {
  int bytes = (id * 37) % 200;
  if (id % 97 == 0) bytes += 5000;
  int size = (int)sizeof(Seed) + bytes;
  Seed *s = (Seed *)CmiAlloc(size);
  s->header.messageSize = size;
  CmiSetHandler(s, CpvAccess(seedIdx));
  s->self = s;
  s->id = id;
  s->depth = depth;
  s->bytes = bytes;
  for (int i = 0; i < bytes; i++) s->data[i] = (unsigned char)(id + i);
  CldEnqueue(CLD_ANYWHERE, s, CpvAccess(infoIdx));
}

static void sendEmpty(int pe, int handler) {
  CmiMessageHeader *m = (CmiMessageHeader *)CmiAlloc(sizeof(CmiMessageHeader));
  m->messageSize = sizeof(CmiMessageHeader);
  CmiSetHandler(m, handler);
  if (pe < 0) CmiSyncBroadcastAllAndFree(sizeof(CmiMessageHeader), m);
  else CmiSyncSendAndFree(pe, sizeof(CmiMessageHeader), m);
}

static void seed_handler(void *vmsg) {
  Seed *s = (Seed *)vmsg;
  if (s->self != nullptr && s->self != s)
    CmiAbort("seed_tree: node %d was moved without being packed", s->id);
  if (s->id < 1 || s->id > nodes)
    CmiAbort("seed_tree: bad node number %d", s->id);
  for (int i = 0; i < s->bytes; i++)
    if (s->data[i] != (unsigned char)(s->id + i))
      CmiAbort("seed_tree: node %d: byte %d is wrong", s->id, i);
  ranHere[s->id]++;
  ran++;
  // some work, so that the other PEs have time to take part
  double end = CmiWallTimer() + 5e-6;
  while (CmiWallTimer() < end) {}
  int id = s->id, depth = s->depth;
  CmiFree(s);
  if (depth < treeDepth) {
    spawn(2 * id, depth + 1);
    spawn(2 * id + 1, depth + 1);
  } else {
    sendEmpty(0, CpvAccess(doneIdx));
  }
}

static void done_handler(void *vmsg) {
  CmiFree(vmsg);
  // a parent runs before its children, so with all leaves run the tree is done
  if (++leavesDone == (nodes + 1) / 2) sendEmpty(-1, CpvAccess(askIdx));
}

static void ask_handler(void *vmsg) {
  CmiFree(vmsg);
  int size = (int)sizeof(Report) + nodes;
  Report *r = (Report *)CmiAlloc(size);
  r->header.messageSize = size;
  CmiSetHandler(r, CpvAccess(reportIdx));
  r->pe = CmiMyPe();
  r->ran = ran;
  memcpy(r->count, ranHere.data(), nodes + 1);
  CmiSyncSendAndFree(0, size, r);
}

static void report_handler(void *vmsg) {
  Report *r = (Report *)vmsg;
  total += r->ran;
  if (r->pe != 0) elsewhere += r->ran;
  for (int id = 1; id <= nodes; id++) counts[id] += r->count[id];
  CmiFree(r);
  if (++reports < CmiNumPes()) return;
  for (int id = 1; id <= nodes; id++)
    if (counts[id] != 1)
      CmiAbort("seed_tree: node %d ran %d times", id, counts[id]);
  if (total != nodes)
    CmiAbort("seed_tree: %ld nodes ran, expected %d", total, nodes);
  if (CmiNumPes() > 1 && strcmp(CldGetStrategy(), "none") != 0 &&
      elsewhere == 0)
    CmiAbort("seed_tree: every node ran on PE 0");
  CmiPrintf("seed_tree: ok, strategy %s, %d nodes, %ld ran off PE 0\n",
            CldGetStrategy(), nodes, elsewhere);
  sendEmpty(-1, CpvAccess(exitIdx));
}

static void exit_handler(void *vmsg) {
  CmiFree(vmsg);
  CsdExitScheduler();
}

static void start(int argc, char **argv) {
  CpvInitialize(int, seedIdx);
  CpvInitialize(int, infoIdx);
  CpvInitialize(int, doneIdx);
  CpvInitialize(int, askIdx);
  CpvInitialize(int, reportIdx);
  CpvInitialize(int, exitIdx);
  CpvAccess(seedIdx) = CmiRegisterHandler(seed_handler);
  CpvAccess(infoIdx) = CldRegisterInfoFn(info_fn);
  CpvAccess(doneIdx) = CmiRegisterHandler(done_handler);
  CpvAccess(askIdx) = CmiRegisterHandler(ask_handler);
  CpvAccess(reportIdx) = CmiRegisterHandler(report_handler);
  CpvAccess(exitIdx) = CmiRegisterHandler(exit_handler);
  ranHere.assign(nodes + 1, 0);
  if (CmiMyPe() == 0) {
    counts.assign(nodes + 1, 0);
    spawn(1, 0);
  }
}

int main(int argc, char **argv) {
  nodes = (1 << (treeDepth + 1)) - 1;
  ConverseInit(argc, argv, start);
  return 0;
}
