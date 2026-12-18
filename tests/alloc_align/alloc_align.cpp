// Every block CmiAlloc returns is 64-byte aligned (doc/internals/
// comm-backend.md, "Message memory layout").
//
// Each PE allocates sizes from 1 byte to past BIG_MSG (16 MiB, where the LCI
// backend stops using its message pool), with sizes on both sides of every
// pool size-class boundary, checks the address, writes every byte and frees
// the block. Blocks under 1 MiB are held until the end of the pass, so later
// ones come from slots cut at other places in the pool's blocks.
//
// Then each PE sends one message of each size to a PE of its own process,
// which frees a block of the sender's pool, and to a PE of another process,
// whose copy is a block of the receiver's pool written by the network. Each
// receiver checks the address and the contents of what it gets.
//
// With one process the backend is absent and CmiAlloc takes the fallback
// allocator; the multi-process runs take the LCI pool and, for 16 MiB and up,
// the out-of-pool allocation.
#include "converse.h"
#include <cstdint>
#include <cstring>
#include <vector>

static const int kMiB = 1 << 20;
static const int kBigMsg = 16 * kMiB;

struct Msg {
  CmiMessageHeader header;
  int size;
};

static int recvHandler, doneHandler;
CpvStaticDeclare(int, expected);
CpvStaticDeclare(int, received);
CpvStaticDeclare(int, done);

static void checkAligned(void *p, int size, const char *what) {
  uintptr_t off = (uintptr_t)p % CMI_ALLOC_ALIGN;
  if (off != 0)
    CmiAbort("alloc_align: %s of %d bytes on PE %d is at %p, %d bytes past a "
             "64-byte boundary\n",
             what, size, CmiMyPe(), p, (int)off);
}

static unsigned char pattern(int size, int i) {
  return (unsigned char)(size * 31 + i * 7 + 1);
}

// Sizes on both sides of each boundary that the pool's size classes (powers
// of two, less the bytes in front of the data) or the 64-byte rounding of a
// request can fall on, from 256 bytes to 32 MiB.
static std::vector<int> allocSizes() {
  std::vector<int> v = {1, 15, 16, 17, 31, 32, 33, 63, 64, 65, 100, 127, 128};
  const int offs[] = {-176, -175, -129, -128, -127, -65, -64, -63, -32, -1, 0, 1};
  for (long p = 256; p <= 32L * kMiB; p *= 2)
    for (int o : offs)
      v.push_back((int)(p + o));
  v.push_back(kBigMsg - (int)sizeof(CmiChunkHeader));
  v.push_back(48 * kMiB + 7);
  return v;
}

// The sizes sent as messages: fewer, to keep the network traffic small
static std::vector<int> sendSizes() {
  std::vector<int> v = {(int)sizeof(Msg), (int)sizeof(Msg) + 1, 100, 127};
  const int offs[] = {-128, -127, -1, 0, 1};
  for (int p = 256; p <= kMiB; p *= 2)
    for (int o : offs)
      v.push_back(p + o);
  v.push_back(kBigMsg - 64);
  v.push_back(kBigMsg - (int)sizeof(CmiChunkHeader));
  v.push_back(kBigMsg + 1);
  v.push_back(24 * kMiB + 3);
  return v;
}

static void allocPass() {
  std::vector<void *> held;
  for (int size : allocSizes()) {
    unsigned char *p = (unsigned char *)CmiAlloc(size);
    checkAligned(p, size, "CmiAlloc");
    for (int i = 0; i < size; i++) p[i] = pattern(size, i);
    for (int i = 0; i < size; i += 4093)
      if (p[i] != pattern(size, i)) CmiAbort("alloc_align: block overwritten\n");
    if (size < kMiB)
      held.push_back(p);
    else
      CmiFree(p);
  }
  for (size_t i = held.size(); i-- > 0;) CmiFree(held[i]);
}

static void maybeFinish() {
  if (CpvAccess(received) == CpvAccess(expected)) {
    Msg *d = (Msg *)CmiAlloc(sizeof(Msg));
    CmiSetHandler(d, doneHandler);
    CmiSyncSendAndFree(0, sizeof(Msg), d);
  }
}

static void recvFn(void *vmsg) {
  Msg *m = (Msg *)vmsg;
  int size = m->size;
  checkAligned(m, size, "received message");
  unsigned char *p = (unsigned char *)m;
  for (int i = (int)sizeof(Msg); i < size; i++)
    if (p[i] != pattern(size, i))
      CmiAbort("alloc_align: received message of %d bytes differs at byte %d\n",
               size, i);
  CmiFree(m);
  CpvAccess(received)++;
  maybeFinish();
}

static void doneFn(void *msg) {
  CmiFree(msg);
  if (++CpvAccess(done) == CmiNumPes()) {
    CmiPrintf("alloc_align: %d PEs in %d processes, %zu sizes allocated, %zu "
              "sent, every block 64-byte aligned PASS\n",
              CmiNumPes(), CmiNumNodes(), allocSizes().size(),
              sendSizes().size());
    CmiExit(0);
  }
}

static void sendAll(int dest) {
  for (int size : sendSizes()) {
    Msg *m = (Msg *)CmiAlloc(size);
    checkAligned(m, size, "CmiAlloc");
    unsigned char *p = (unsigned char *)m;
    for (int i = (int)sizeof(Msg); i < size; i++) p[i] = pattern(size, i);
    m->size = size;
    CmiSetHandler(m, recvHandler);
    CmiSyncSendAndFree(dest, size, m);
  }
}

static void start(int argc, char **argv) {
  CpvInitialize(int, expected);
  CpvInitialize(int, received);
  CpvInitialize(int, done);
  CpvAccess(received) = 0;
  CpvAccess(done) = 0;
  recvHandler = CmiRegisterHandler(recvFn);
  doneHandler = CmiRegisterHandler(doneFn);

  allocPass();

  // The same process: the next rank. Another process: the PE one process
  // further on. Both maps are permutations, so every PE gets one stream from
  // each that applies.
  const int n = (int)sendSizes().size();
  const bool local = CmiMyNodeSize() > 1;
  const bool remote = CmiNumNodes() > 1;
  CpvAccess(expected) = n * ((local ? 1 : 0) + (remote ? 1 : 0));
  if (local)
    sendAll(CmiNodeFirst(CmiMyNode()) + (CmiMyRank() + 1) % CmiMyNodeSize());
  if (remote) sendAll((CmiMyPe() + CmiMyNodeSize()) % CmiNumPes());
  maybeFinish();
}

int main(int argc, char **argv) {
  ConverseInit(argc, argv, start, 0, 0);
  return 0;
}
