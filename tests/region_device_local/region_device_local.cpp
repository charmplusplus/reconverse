/***************************************************************
  Device regions within one process (conv-region.h, "Device memory").

  Runs under the mock device operations (CmiDeviceOpsMock: device memory is
  host memory on two devices, and a copy lands one scheduler iteration after
  it is issued), or, with the argument `native`, under CmiDeviceOpsNative in
  a CUDA or HIP build (by hand, on a node with two GPUs). The test installs
  a table that forwards to one of them and records each PE's batches. With
  +pe 1 the origins share the owner's PE; with more, they are other PEs of
  its process, each with a stream of its own (PE 0 uses the default stream,
  NULL). The argument names the case; it prints "<case> PASS" or aborts.
  Every passing case ends with the QD hook's counts balanced.

    put        a device region of user memory (CmiRegionCreate) on device 0,
               a piece per origin; two puts per origin per round from device
               memory; every byte checked every round
    rounds     the same over CmiRegionAlloc, with the number of origins
               varying per round
    other_device  the region on device 1; one half of each piece from
               device 0, the other from host memory
    local      source completion: an origin's local counter fires once per
               round's 4 puts, and its action overwrites the source at once
               (a completion before the copy would show in the data)
    get        each PE's device region is read by the next PE into device
               memory of device 1, in two halves with a local counter
    nocounter  puts through a target with no counter; the origin's local
               counter says each has landed; teardown through detach done
               callbacks
    actions    a handler action (CmiCounterFiredMsg) and no action (the owner
               polls CmiCounterValue)
    qd         a device put or get is created for QD from its call to its
               completion, and in flight on its attachment until then; a
               round of two puts counts 2 for the round and 2 for the copies
    batch256, batch257  one origin's 256 (257) puts on one stream in one
               handler: one batch of 256 (and one of 1); one firing of a
               counter of N 256 (257) with every byte
    batch_fallback  the batch call refused: one copy per put, same result
    stream_change  puts on streams A A A B B A, then CmiRegionDeviceFlush,
               then A A: four batches of 3, 2, 1 and 2
    errors     the return codes: a put or get larger than its piece or past
               its end (CMI_REGION_ECAPACITY), a layout
               (CMI_REGION_EUNSUPPORTED), a counter-only target
               (CMI_REGION_ENOREGION); none is counted or in flight
  These must abort (the CTest entry matches the library's message):
    wrong_device    memory of device 0 given as device 1
    not_device      host memory given as CMI_MEM_DEVICE
    device_as_host  device memory given as CMI_MEM_HOST
    managed         managed memory given as CMI_MEM_DEVICE
    alloc_device    CmiRegionAlloc on a device that does not exist
    no_ops          a device region with no device operations installed
    ops_change      another table installed once a device region exists
 ****************************************************************/

#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "converse.h"
#include "conv-region.h"

#if CMK_CUDA
#include <cuda_runtime.h>
#elif CMK_HIP
#include <hip/hip_runtime.h>
#endif

static const char *g_mode = "";
static bool g_native = false;
static bool g_noOps = false;
static const int kRounds = 50;
static const int kPiece = 256;

// ------------------------------------------------ the recording table
static const CmiDeviceOps *g_base = nullptr;
static CmiDeviceOps g_ops;
struct BatchCall {
  size_t k;
  void *stream;
};
static thread_local std::vector<BatchCall> t_batchCalls;
static thread_local int t_copies = 0, t_completions = 0;
static std::atomic<bool> g_refuseBatch{false};
static std::atomic<const char *> g_managed{nullptr}; // reported as managed
static const size_t kManagedBytes = 64;

static int wPointerDevice(const void *p) {
  const char *m = g_managed.load();
  if (m != nullptr && (const char *)p >= m && (const char *)p < m + kManagedBytes)
    return CMI_DEVICE_MANAGED;
  return g_base->pointerDevice(p);
}
static int wCopyAsync(void *d, const void *s, size_t n, void *st) {
  t_copies++;
  return g_base->copyAsync(d, s, n, st);
}
static int wCopyBatchAsync(void **d, const void **s, size_t *n, size_t k,
                           void *st) {
  t_batchCalls.push_back({k, st});
  if (g_refuseBatch.load() || g_base->copyBatchAsync == nullptr) return 1;
  return g_base->copyBatchAsync(d, s, n, k, st);
}
static void wOnComplete(void *st, void (*fn)(void *), void *arg) {
  t_completions++;
  g_base->onComplete(st, fn, arg);
}

// ------------------------------------------------------------ helpers
static std::atomic<long> g_created{0}, g_processed{0};
static void qdHook(int c, int p) {
  g_created += c;
  g_processed += p;
}

static void fail(const char *fmt, ...) {
  char s[512];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(s, sizeof(s), fmt, ap);
  va_end(ap);
  CmiAbort("region_device_local %s FAIL: %s\n", g_mode, s);
}

static void balanced(const char *when) {
  if (g_created.load() != g_processed.load())
    fail("%s: QD created %ld, processed %ld", when, g_created.load(),
         g_processed.load());
}

static void pass(const char *what) {
  balanced("at the end");
  CmiPrintf("region_device_local %s PASS: %d PEs; %s\n", g_mode, CmiNumPes(),
            what);
  CmiExit(0);
}

static void ok(int rc, const char *what) {
  if (rc != CMI_REGION_OK) fail("%s returned %d", what, rc);
}

static int npes() { return CmiNumPes(); }

static unsigned char pat(int round, int origin, size_t i) {
  return (unsigned char)(round * 131 + origin * 31 + i * 7 + 1);
}

static void *devAlloc(size_t n, int dev) {
  void *p = g_ops.allocDevice(n, dev);
  if (p == nullptr) fail("allocDevice(%zu, %d)", n, dev);
  return p;
}

// Synchronous copies between host and device memory, outside the batches:
// plain memcpy under the mock (its device memory is host memory), so that
// the batches' timing is not changed; a copy and a wait otherwise.
static void devCopy(void *dst, const void *src, size_t n) {
  if (!g_native) {
    memcpy(dst, src, n);
    return;
  }
  std::atomic<bool> done{false};
  if (g_base->copyAsync(dst, src, n, nullptr) != 0) fail("copyAsync");
  g_base->onComplete(nullptr, [](void *a) { *(std::atomic<bool> *)a = true; },
                     &done);
  while (!done.load()) g_base->poll();
}

// Writes the pattern of (round, origin) for bytes [from, from + n) to p.
static void fillDev(void *p, int round, int origin, size_t from, size_t n) {
  std::vector<unsigned char> h(n);
  for (size_t i = 0; i < n; i++) h[i] = pat(round, origin, from + i);
  devCopy(p, h.data(), n);
}

static void expectDev(const void *p, int round, int origin, size_t from,
                      size_t n, const char *what) {
  std::vector<unsigned char> h(n);
  devCopy(h.data(), p, n);
  for (size_t i = 0; i < n; i++)
    if (h[i] != pat(round, origin, from + i))
      fail("%s: byte %zu is %d, expected %d (round %d, origin %d)", what,
           from + i, h[i], pat(round, origin, from + i), round, origin);
}

static void *makeStream(int i) {
#if CMK_CUDA
  if (g_native) {
    cudaStream_t s;
    if (cudaStreamCreate(&s) != cudaSuccess) fail("cudaStreamCreate");
    return (void *)s;
  }
#elif CMK_HIP
  if (g_native) {
    hipStream_t s;
    if (hipStreamCreate(&s) != hipSuccess) fail("hipStreamCreate");
    return (void *)s;
  }
#endif
  return (void *)(uintptr_t)(0x1000 + i);
}

// This PE's stream: NULL (the default stream) on PE 0.
static thread_local void *t_stream = nullptr;
static void *myStream() {
  if (CmiMyPe() != 0 && t_stream == nullptr) t_stream = makeStream(CmiMyPe());
  return t_stream;
}

// ----------------------------------------------------------- messages
enum Op { OP_PUT, OP_ACK, OP_DETACH, OP_GET, OP_GOT, OP_FINISHED,
          OP_DETACHED, OP_DESTROYED, OP_LANDED, OP_POLL, OP_RUN, OP_REPORT };
struct Msg {
  char core[CmiMsgHeaderSizeBytes];
  int op, round, from, a;
  CmiTarget t;
};
CpvDeclare(int, msgIdx);
CpvDeclare(int, firedIdx);
static void (*g_on)(Msg *) = nullptr;

static void sendMsg(int pe, int op, int round = 0, const CmiTarget *t = nullptr,
                    int a = 0) {
  Msg *m = (Msg *)CmiAlloc(sizeof(Msg));
  memset((char *)m + CmiMsgHeaderSizeBytes, 0, sizeof(Msg) - CmiMsgHeaderSizeBytes);
  m->op = op;
  m->round = round;
  m->from = CmiMyPe();
  m->a = a;
  if (t) m->t = *t;
  CmiSetHandler(m, CpvAccess(msgIdx));
  CmiSyncSendAndFree(pe, sizeof(Msg), m);
}

static void msgHandler(void *v) {
  Msg *m = (Msg *)v;
  g_on(m);
  CmiFree(m);
}

// One origin's state on its PE.
struct Origin {
  CmiAttachment att = nullptr;
  void *src = nullptr;
  std::vector<unsigned char> host;
  CmiCounter local = nullptr;
  void *dst = nullptr;
  int localFired = 0, pending = 0, round = 0, owner = 0;
};
static thread_local Origin t_o;

static CmiAttachment attOf(Msg *m) {
  if (t_o.att == nullptr) t_o.att = CmiAttachTarget(&m->t);
  return t_o.att;
}

// Detaches this PE's attachment, if any, and tells PE 0.
static void detach() {
  if (t_o.att != nullptr) CmiDetachTarget(t_o.att, nullptr, nullptr);
  t_o.att = nullptr;
  sendMsg(0, OP_ACK);
}

// ------------------------------------------- put, rounds, other_device
namespace put {
bool variable, other;
CmiRegion r;
CmiCounter c;
std::vector<CmiTarget> t;
void *base;
int round, acks, dones;
int K(int rr) { return variable ? 1 + rr % npes() : npes(); }
void sendRound(int rr) {
  for (int o = 0; o < K(rr); o++) sendMsg(o, OP_PUT, rr, &t[o]);
}
void allDone(void *) {
  if (++dones == 2) pass("two puts per origin per round, every byte checked");
}
void onRound(void *, CmiCounter) {
  for (int o = 0; o < K(round); o++)
    expectDev((char *)base + o * kPiece, round, o, 0, kPiece, "piece");
  if (round == kRounds) {
    for (int o = 0; o < npes(); o++) sendMsg(o, OP_DETACH);
    return;
  }
  round++;
  CmiCounterRearm(c, 2 * K(round));
  sendRound(round);
}
void originPut(Msg *m) {
  int me = CmiMyPe();
  if (t_o.src == nullptr) {
    t_o.src = devAlloc(kPiece, 0);
    t_o.host.resize(kPiece);
  }
  fillDev(t_o.src, m->round, me, 0, kPiece);
  for (int i = 0; i < kPiece; i++) t_o.host[i] = pat(m->round, me, i);
  const void *second = other ? (const void *)(t_o.host.data() + kPiece / 2)
                             : (const void *)((char *)t_o.src + kPiece / 2);
  ok(CmiPut(attOf(m), 0, t_o.src, kPiece / 2, nullptr, nullptr, myStream()),
     "CmiPut");
  ok(CmiPut(attOf(m), kPiece / 2, second, kPiece / 2, nullptr, nullptr,
            myStream()),
     "CmiPut");
}
void on(Msg *m) {
  switch (m->op) {
  case OP_PUT: originPut(m); break;
  case OP_DETACH: detach(); break;
  case OP_ACK:
    if (++acks == npes()) {
      CmiRegionDestroy(r, 0, allDone, nullptr);
      CmiCounterDestroy(c, 0, allDone, nullptr);
    }
    break;
  }
}
void start(bool var, bool oth) {
  variable = var;
  other = oth;
  g_on = on;
  size_t bytes = (size_t)npes() * kPiece;
  int dev = other ? 1 : 0;
  if (variable) {
    base = CmiRegionAlloc(bytes, CMI_MEM_DEVICE, dev, 0, &r);
  } else {
    base = devAlloc(bytes, dev);
    r = CmiRegionCreate(base, bytes, CMI_MEM_DEVICE, dev, 0);
  }
  for (int o = 0; o < npes(); o++)
    if (CmiRegionAddPiece(r, (size_t)o * kPiece, kPiece, nullptr, 0) != o)
      fail("piece numbers");
  c = CmiCounterCreate(2 * K(1), CmiCounterActionFn(onRound, nullptr), 0);
  for (int o = 0; o < npes(); o++) t.push_back(CmiTargetMake(r, o, c));
  round = 1;
  sendRound(1);
}
} // namespace put

// --------------------------------------------------------------- local
namespace localm {
CmiRegion r;
CmiCounter c;
std::vector<CmiTarget> t;
void *base;
int round, acks, dones;
const int kParts = 4, kPart = kPiece / kParts;
void allDone(void *) {
  if (++dones == 2) pass("the local counter fired once per round, after its copies");
}
void issue(int rr) {
  int me = CmiMyPe();
  fillDev(t_o.src, rr, me, 0, kPiece);
  for (int p = 0; p < kParts; p++)
    ok(CmiPut(t_o.att, p * kPart, (char *)t_o.src + p * kPart, kPart, nullptr,
              t_o.local, myStream()),
       "CmiPut");
}
void onLocal(void *, CmiCounter L) {
  t_o.localFired++;
  // the source may be reused: overwrite it now
  fillDev(t_o.src, 1000, 0, 0, kPiece);
  CmiCounterRearm(L, kParts);
  if (t_o.pending != 0) {
    int rr = t_o.pending;
    t_o.pending = 0;
    issue(rr);
  }
}
void onRound(void *, CmiCounter) {
  for (int o = 0; o < npes(); o++)
    expectDev((char *)base + o * kPiece, round, o, 0, kPiece, "piece");
  if (round == kRounds) {
    for (int o = 0; o < npes(); o++) sendMsg(o, OP_DETACH);
    return;
  }
  round++;
  CmiCounterRearm(c, kParts * npes());
  for (int o = 0; o < npes(); o++) sendMsg(o, OP_PUT, round, &t[o]);
}
void on(Msg *m) {
  switch (m->op) {
  case OP_PUT:
    attOf(m);
    if (t_o.src == nullptr) {
      t_o.src = devAlloc(kPiece, 0);
      t_o.local = CmiCounterCreate(kParts, CmiCounterActionFn(onLocal, nullptr), 0);
    }
    // the previous round's local action has not run yet: it issues this one
    if (t_o.localFired < m->round - 1) t_o.pending = m->round;
    else issue(m->round);
    break;
  case OP_DETACH:
    // the last local action may not have run yet: its message and this one
    // come through different queues
    if (t_o.localFired < kRounds) {
      sendMsg(CmiMyPe(), OP_DETACH);
      break;
    }
    if (t_o.localFired != kRounds || t_o.pending != 0)
      fail("PE %d's local counter fired %d times in %d rounds", CmiMyPe(),
           t_o.localFired, kRounds);
    detach();
    break;
  case OP_ACK:
    if (++acks == npes()) {
      CmiRegionDestroy(r, 0, allDone, nullptr);
      CmiCounterDestroy(c, 0, allDone, nullptr);
    }
    break;
  }
}
void start() {
  g_on = on;
  base = CmiRegionAlloc((size_t)npes() * kPiece, CMI_MEM_DEVICE, 0, 0, &r);
  for (int o = 0; o < npes(); o++)
    CmiRegionAddPiece(r, (size_t)o * kPiece, kPiece, nullptr, 0);
  c = CmiCounterCreate(kParts * npes(), CmiCounterActionFn(onRound, nullptr), 0);
  for (int o = 0; o < npes(); o++) t.push_back(CmiTargetMake(r, o, c));
  round = 1;
  for (int o = 0; o < npes(); o++) sendMsg(o, OP_PUT, 1, &t[o]);
}
} // namespace localm

// ----------------------------------------------------------------- get
namespace getm {
// on each PE: the region it owns, and its round
thread_local CmiRegion r;
thread_local void *mem;
thread_local CmiTarget tr;
thread_local int round;
int finished, destroyed; // PE 0
const int kGetRounds = 20;
void ownerRound() {
  fillDev(mem, round, CmiMyPe(), 0, kPiece);
  sendMsg((CmiMyPe() + 1) % npes(), OP_GET, round, &tr);
}
void onGot(void *, CmiCounter L) {
  expectDev(t_o.dst, t_o.round, t_o.owner, 0, kPiece, "the get's data");
  CmiCounterRearm(L, 2);
  sendMsg(t_o.owner, OP_GOT, t_o.round);
}
void detached(void *) { sendMsg(t_o.owner, OP_DETACHED); }
void destroyedFn(void *) { sendMsg(0, OP_DESTROYED); }
void on(Msg *m) {
  switch (m->op) {
  case OP_RUN:
    mem = CmiRegionAlloc(kPiece, CMI_MEM_DEVICE, 0, 0, &r);
    tr = CmiTargetMake(r, CMI_PIECE_ALL, nullptr);
    round = 1;
    ownerRound();
    break;
  case OP_GET:
    attOf(m);
    if (t_o.dst == nullptr) {
      t_o.dst = devAlloc(kPiece, 1);
      t_o.local = CmiCounterCreate(2, CmiCounterActionFn(onGot, nullptr), 0);
    }
    t_o.round = m->round;
    t_o.owner = m->from;
    ok(CmiGet(t_o.dst, kPiece / 2, nullptr, t_o.att, 0, t_o.local, myStream()),
       "CmiGet");
    ok(CmiGet((char *)t_o.dst + kPiece / 2, kPiece / 2, nullptr, t_o.att,
              kPiece / 2, t_o.local, myStream()),
       "CmiGet");
    break;
  case OP_GOT:
    if (round == kGetRounds) {
      sendMsg(0, OP_FINISHED);
    } else {
      round++;
      ownerRound();
    }
    break;
  case OP_FINISHED:
    if (++finished == npes())
      for (int pe = 0; pe < npes(); pe++) sendMsg(pe, OP_DETACH);
    break;
  case OP_DETACH:
    CmiDetachTarget(t_o.att, detached, nullptr);
    t_o.att = nullptr;
    break;
  case OP_DETACHED:
    CmiRegionDestroy(r, 0, destroyedFn, nullptr);
    break;
  case OP_DESTROYED:
    if (++destroyed == npes()) pass("gets into another device, every byte checked");
    break;
  }
}
void start() {
  g_on = on;
  for (int pe = 0; pe < npes(); pe++) sendMsg(pe, OP_RUN);
}
} // namespace getm

// ----------------------------------------------------------- nocounter
namespace nocount {
CmiRegion r;
std::vector<CmiTarget> t;
void *base;
int round, landed, dones;
void onLocal(void *, CmiCounter L) {
  // the source may be reused: overwrite it now
  fillDev(t_o.src, 1000, 0, 0, kPiece);
  CmiCounterRearm(L, 1);
  sendMsg(t_o.owner, OP_LANDED);
}
void detached(void *) { sendMsg(t_o.owner, OP_DETACHED); }
void destroyedFn(void *) { pass("puts without a counter, each known landed by its local counter"); }
void sendRound() {
  for (int o = 0; o < npes(); o++) sendMsg(o, OP_PUT, round, &t[o]);
}
void on(Msg *m) {
  switch (m->op) {
  case OP_PUT:
    attOf(m);
    if (t_o.src == nullptr) {
      t_o.src = devAlloc(kPiece, 0);
      t_o.local = CmiCounterCreate(1, CmiCounterActionFn(onLocal, nullptr), 0);
    }
    t_o.owner = m->from;
    fillDev(t_o.src, m->round, CmiMyPe(), 0, kPiece);
    ok(CmiPut(t_o.att, 0, t_o.src, kPiece, nullptr, t_o.local, myStream()),
       "CmiPut");
    break;
  case OP_LANDED:
    if (++landed < npes()) break;
    landed = 0;
    for (int o = 0; o < npes(); o++)
      expectDev((char *)base + o * kPiece, round, o, 0, kPiece, "piece");
    if (round == kRounds) {
      for (int o = 0; o < npes(); o++) sendMsg(o, OP_DETACH);
    } else {
      round++;
      sendRound();
    }
    break;
  case OP_DETACH:
    CmiDetachTarget(t_o.att, detached, nullptr);
    t_o.att = nullptr;
    break;
  case OP_DETACHED:
    if (++dones == npes()) CmiRegionDestroy(r, 0, destroyedFn, nullptr);
    break;
  }
}
void start() {
  g_on = on;
  base = CmiRegionAlloc((size_t)npes() * kPiece, CMI_MEM_DEVICE, 0, 0, &r);
  for (int o = 0; o < npes(); o++) {
    CmiRegionAddPiece(r, (size_t)o * kPiece, kPiece, nullptr, 0);
    t.push_back(CmiTargetMake(r, o, nullptr));
  }
  round = 1;
  sendRound();
}
} // namespace nocount

// ------------------------------------------------------------- actions
namespace actions {
CmiRegion r;
CmiCounter ch, cn;
std::vector<CmiTarget> th, tn;
void *base;
int phase, round, acks, dones;
// a: which counter's targets the message carries (0 ch, 1 cn)
void sendRound(std::vector<CmiTarget> &t, int which) {
  for (int o = 0; o < npes(); o++) sendMsg(o, OP_PUT, round, &t[o], which);
}
void check() {
  for (int o = 0; o < npes(); o++)
    expectDev((char *)base + o * kPiece, round, o, 0, kPiece, "piece");
}
void next();
void firedHandler(void *v) {
  CmiCounterFiredMsg *m = (CmiCounterFiredMsg *)v;
  if (m->counter != ch || (int)m->round != round)
    fail("the handler got round %u, expected %d", m->round, round);
  CmiFree(m);
  check();
  next();
}
void allDone(void *) {
  if (++dones == 3) pass("a handler action and no action");
}
void next() {
  round++;
  if (round <= 2) {
    CmiCounterRearm(ch, npes());
    sendRound(th, 0);
  } else if (round <= 4) {
    if (round == 4) CmiCounterRearm(cn, npes());
    sendRound(tn, 1);
    sendMsg(0, OP_POLL);
  } else {
    for (int o = 0; o < npes(); o++) sendMsg(o, OP_DETACH);
  }
}
void on(Msg *m) {
  switch (m->op) {
  case OP_PUT:
    if (t_o.att != nullptr && t_o.round != m->a) {
      CmiDetachTarget(t_o.att, nullptr, nullptr);
      t_o.att = nullptr;
    }
    t_o.round = m->a;
    attOf(m);
    if (t_o.src == nullptr) t_o.src = devAlloc(kPiece, 0);
    fillDev(t_o.src, m->round, CmiMyPe(), 0, kPiece);
    ok(CmiPut(t_o.att, 0, t_o.src, kPiece, nullptr, nullptr, myStream()),
       "CmiPut");
    break;
  case OP_POLL:
    if (CmiCounterValue(cn) > 0) {
      sendMsg(0, OP_POLL);
    } else {
      check();
      next();
    }
    break;
  case OP_DETACH: detach(); break;
  case OP_ACK:
    if (++acks == npes()) {
      CmiRegionDestroy(r, 0, allDone, nullptr);
      CmiCounterDestroy(ch, 0, allDone, nullptr);
      CmiCounterDestroy(cn, 0, allDone, nullptr);
    }
    break;
  }
}
void start() {
  g_on = on;
  base = CmiRegionAlloc((size_t)npes() * kPiece, CMI_MEM_DEVICE, 0, 0, &r);
  ch = CmiCounterCreate(npes(), CmiCounterActionHandler(CpvAccess(firedIdx)), 0);
  cn = CmiCounterCreate(npes(), CmiCounterActionNone(), 0);
  for (int o = 0; o < npes(); o++) {
    CmiRegionAddPiece(r, (size_t)o * kPiece, kPiece, nullptr, 0);
    th.push_back(CmiTargetMake(r, o, ch));
    tn.push_back(CmiTargetMake(r, o, cn));
  }
  round = 1;
  sendRound(th, 0);
}
} // namespace actions

// ------------------------------------------------------------------ qd
namespace qd {
CmiRegion r;
CmiCounter c, L;
CmiAttachment an, ac;
void *mem, *src, *dst;
int step;
long open() { return g_created.load() - g_processed.load(); }
void allDone(void *) {
  if (++step == 13) pass("a device copy is counted from its call to its completion");
}
void onRound(void *, CmiCounter) {
  // the round's 2 were processed when this action started; the copies' 2
  // at their completion, before it
  balanced("in the round's action");
  expectDev(mem, 7, 0, 0, 64, "the round's data");
  CmiDetachTarget(an, nullptr, nullptr);
  CmiDetachTarget(ac, nullptr, nullptr);
  step = 10;
  CmiRegionDestroy(r, 0, allDone, nullptr);
  CmiCounterDestroy(c, 0, allDone, nullptr);
  CmiCounterDestroy(L, 0, allDone, nullptr);
}
void on(Msg *m) {
  if (m->op != OP_POLL) return;
  if (CmiAttachmentInFlight(an) != 0) {
    sendMsg(0, OP_POLL);
    return;
  }
  if (step == 1) {
    balanced("after a put without a counter completed");
    expectDev(mem, 5, 0, 0, 64, "the put's data");
    // a get with a local counter that has no action
    ok(CmiGet(dst, 64, nullptr, an, 0, L, myStream()), "CmiGet");
    if (open() != 1 || CmiAttachmentInFlight(an) != 1)
      fail("a get in flight: QD open %ld, in flight %d", open(),
           CmiAttachmentInFlight(an));
    step = 2;
    sendMsg(0, OP_POLL);
  } else if (step == 2) {
    balanced("after the get completed");
    if (CmiCounterValue(L) != 0) fail("the local counter is %d", CmiCounterValue(L));
    expectDev(dst, 5, 0, 0, 64, "the get's data");
    // a round of two puts into a counter with an action
    fillDev(src, 7, 0, 0, 64);
    ok(CmiPut(ac, 0, src, 32, nullptr, nullptr, myStream()), "CmiPut");
    ok(CmiPut(ac, 32, (char *)src + 32, 32, nullptr, nullptr, myStream()), "CmiPut");
    if (open() != 4) fail("a round of 2 device puts: QD open %ld, expected 4", open());
    if (CmiCounterValue(c) != 2)
      fail("the counter is %d before the copies completed", CmiCounterValue(c));
    step = 3;
  }
}
void start() {
  g_on = on;
  mem = CmiRegionAlloc(64, CMI_MEM_DEVICE, 0, 0, &r);
  src = devAlloc(64, 0);
  dst = devAlloc(64, 0);
  c = CmiCounterCreate(2, CmiCounterActionFn(onRound, nullptr), 0);
  L = CmiCounterCreate(1, CmiCounterActionNone(), 0);
  CmiTarget tn = CmiTargetMake(r, CMI_PIECE_ALL, nullptr);
  CmiTarget tc = CmiTargetMake(r, CMI_PIECE_ALL, c);
  an = CmiAttachTarget(&tn);
  ac = CmiAttachTarget(&tc);
  fillDev(src, 5, 0, 0, 64);
  ok(CmiPut(an, 0, src, 64, nullptr, nullptr, myStream()), "CmiPut");
  if (open() != 1 || CmiAttachmentInFlight(an) != 1)
    fail("a put without a counter in flight: QD open %ld, in flight %d",
         open(), CmiAttachmentInFlight(an));
  step = 1;
  sendMsg(0, OP_POLL);
}
} // namespace qd

// ---------------------------------------------- batches and streams
namespace batch {
// The origin (the last PE) issues its puts in one handler; the owner (PE 0)
// asks it for its record once the counter fires.
int n;
std::vector<BatchCall> want; // the batch calls the origin must have made
int wantCopies, wantCompletions;
std::vector<void *> streams; // streams[i] for put i; filled by the origin
CmiRegion r;
CmiCounter c;
CmiTarget t;
void *mem;
const int kBytes = 16;
int dones;
void allDone(void *) {
  if (++dones == 2) pass("batches as expected, one firing, every byte checked");
}
void onRound(void *, CmiCounter) {
  for (int i = 0; i < n; i++)
    expectDev((char *)mem + i * kBytes, 1, i, 0, kBytes, "a put's bytes");
  sendMsg(npes() - 1, OP_REPORT);
}
void report() {
  // the record of this origin's PE
  bool same = t_batchCalls.size() == want.size();
  for (size_t i = 0; same && i < want.size(); i++)
    same = t_batchCalls[i].k == want[i].k &&
           t_batchCalls[i].stream == want[i].stream;
  if (!same) {
    char s[256] = "";
    for (auto &b : t_batchCalls)
      snprintf(s + strlen(s), sizeof(s) - strlen(s), " %zu@%p", b.k, b.stream);
    fail("batch calls:%s; expected %zu", s, want.size());
  }
  if (t_completions != wantCompletions)
    fail("%d completions, expected %d", t_completions, wantCompletions);
  if (!g_native && t_copies != wantCopies)
    fail("%d single copies, expected %d", t_copies, wantCopies);
  CmiDetachTarget(t_o.att, nullptr, nullptr);
  sendMsg(0, OP_ACK);
}
void issue(Msg *m) {
  attOf(m);
  void *src = devAlloc((size_t)n * kBytes, 0);
  for (int i = 0; i < n; i++) fillDev((char *)src + i * kBytes, 1, i, 0, kBytes);
  t_batchCalls.clear();
  t_copies = 0;
  t_completions = 0;
  for (int i = 0; i < n; i++) {
    if (i > 0 && streams[i] == (void *)1) CmiRegionDeviceFlush();
    void *s = streams[i] == (void *)1 ? streams[i - 1] : streams[i];
    ok(CmiPut(t_o.att, i * kBytes, (char *)src + i * kBytes, kBytes, nullptr,
              nullptr, s),
       "CmiPut");
  }
}
void on(Msg *m) {
  switch (m->op) {
  case OP_RUN: issue(m); break;
  case OP_REPORT: report(); break;
  case OP_ACK:
    CmiRegionDestroy(r, 0, allDone, nullptr);
    CmiCounterDestroy(c, 0, allDone, nullptr);
    break;
  }
}
// One stream for every put.
void startN(int count, bool refuse) {
  n = count;
  g_refuseBatch = refuse;
  void *s = makeStream(1);
  streams.assign(n, s);
  for (int done = 0; done < n; done += 256) {
    int k = n - done < 256 ? n - done : 256;
    if (k > 1) want.push_back({(size_t)k, s});
    if (k == 1 || refuse) wantCopies += k;
    wantCompletions++;
  }
}
void begin() {
  g_on = on;
  mem = CmiRegionAlloc((size_t)n * kBytes, CMI_MEM_DEVICE, 0, 0, &r);
  c = CmiCounterCreate(n, CmiCounterActionFn(onRound, nullptr), 0);
  t = CmiTargetMake(r, CMI_PIECE_ALL, c);
  sendMsg(npes() - 1, OP_RUN, 0, &t);
}
void start256() { startN(256, false); begin(); }
void start257() { startN(257, false); begin(); }
void startFallback() { startN(5, true); begin(); }
// A A A B B A, a flush (marked by stream 1), A A.
void startStreams() {
  void *A = makeStream(1), *B = makeStream(2);
  streams = {A, A, A, B, B, A, (void *)1, A};
  n = (int)streams.size();
  want = {{3, A}, {2, B}, {2, A}};
  wantCopies = 1;
  wantCompletions = 4;
  begin();
}
} // namespace batch

// -------------------------------------------------------------- errors
namespace errors {
void never(void *, CmiCounter) { fail("the counter fired"); }
int dones;
void done(void *) {
  if (++dones == 2) pass("ECAPACITY, ENOREGION, EUNSUPPORTED; none counted");
}
void check(int got, int want, const char *what) {
  if (got != want) fail("%s returned %d, expected %d", what, got, want);
}
void start() {
  CmiRegion r;
  CmiRegionAlloc(64, CMI_MEM_DEVICE, 0, 0, &r);
  CmiRegionAddPiece(r, 0, 32, nullptr, 0);
  CmiCounter c = CmiCounterCreate(100, CmiCounterActionFn(never, nullptr), 0);
  CmiTarget tp = CmiTargetMake(r, 0, c), tc = CmiTargetMake(nullptr, 0, c);
  CmiAttachment ap = CmiAttachTarget(&tp), ac = CmiAttachTarget(&tc);
  void *b = devAlloc(64, 0);
  const CmiLayout *layout = (const CmiLayout *)b;
  void *s = myStream();
  check(CmiPut(ap, 0, b, 33, nullptr, nullptr, s), CMI_REGION_ECAPACITY, "a 33-byte put into 32");
  check(CmiPut(ap, 32, b, 1, nullptr, nullptr, s), CMI_REGION_ECAPACITY, "a put past the end");
  check(CmiPut(ap, 33, b, 0, nullptr, nullptr, s), CMI_REGION_ECAPACITY, "an offset past the end");
  check(CmiPut(ap, 0, b, 8, layout, nullptr, s), CMI_REGION_EUNSUPPORTED, "a put with a layout");
  check(CmiPut(ac, 0, b, 8, nullptr, nullptr, s), CMI_REGION_ENOREGION, "a put through a counter-only target");
  check(CmiGet(b, 33, nullptr, ap, 0, nullptr, s), CMI_REGION_ECAPACITY, "a 33-byte get from 32");
  check(CmiGet(b, 8, layout, ap, 0, nullptr, s), CMI_REGION_EUNSUPPORTED, "a get with a layout");
  check(CmiGet(b, 8, nullptr, ac, 0, nullptr, s), CMI_REGION_ENOREGION, "a get through a counter-only target");
  balanced("after the refused calls");
  if (CmiAttachmentInFlight(ap) != 0) fail("a refused call is in flight");
  if (CmiCounterValue(c) != 100) fail("value %d, expected 100", CmiCounterValue(c));
  CmiDetachTarget(ap, nullptr, nullptr);
  CmiDetachTarget(ac, nullptr, nullptr);
  CmiRegionDestroy(r, 0, done, nullptr);
  CmiCounterDestroy(c, 0, done, nullptr);
}
} // namespace errors

// -------------------------------------------------------------- aborts
namespace aborts {
void wrongDevice() {
  void *p = devAlloc(64, 0);
  CmiRegionCreate(p, 64, CMI_MEM_DEVICE, 1, 0);
  fail("not refused");
}
void notDevice() {
  static char host[64];
  CmiRegionCreate(host, 64, CMI_MEM_DEVICE, 0, 0);
  fail("not refused");
}
void deviceAsHost() {
  void *p = devAlloc(64, 0);
  CmiRegionCreate(p, 64, CMI_MEM_HOST, 0, 0);
  fail("not refused");
}
void managed() {
  void *p = devAlloc(kManagedBytes, 0);
  g_managed = (const char *)p;
  CmiRegionCreate(p, kManagedBytes, CMI_MEM_DEVICE, 0, 0);
  fail("not refused");
}
void allocDevice() {
  CmiRegion r;
  CmiRegionAlloc(64, CMI_MEM_DEVICE, 5, 0, &r);
  fail("not refused");
}
void noOps() {
  static char mem[64];
  CmiRegionCreate(mem, 64, CMI_MEM_DEVICE, 0, 0);
  fail("not refused");
}
CmiDeviceOps other;
void opsChange() {
  CmiRegion r;
  CmiRegionAlloc(64, CMI_MEM_DEVICE, 0, 0, &r);
  other = g_ops;
  CmiRegionSetDeviceOps(&other);
  fail("not refused");
}
} // namespace aborts

// ------------------------------------------------------------------ main
static void (*g_start)() = nullptr;

CmiStartFn mymain(int argc, char **argv) {
  (void)argc;
  (void)argv;
  CpvInitialize(int, msgIdx);
  CpvAccess(msgIdx) = CmiRegisterHandler(msgHandler);
  CpvInitialize(int, firedIdx);
  CpvAccess(firedIdx) = CmiRegisterHandler(actions::firedHandler);
  if (CmiMyRank() == 0) {
    CmiRegionSetQdHook(qdHook);
    if (!g_noOps) CmiRegionSetDeviceOps(&g_ops);
  }
  CmiNodeBarrier();
  if (CmiMyPe() == 0) g_start();
  return 0;
}

struct Case {
  const char *name;
  void (*start)();
};

static void startPut() { put::start(false, false); }
static void startRounds() { put::start(true, false); }
static void startOther() { put::start(false, true); }

static const Case kCases[] = {
    {"put", startPut},
    {"rounds", startRounds},
    {"other_device", startOther},
    {"local", localm::start},
    {"get", getm::start},
    {"nocounter", nocount::start},
    {"actions", actions::start},
    {"qd", qd::start},
    {"batch256", batch::start256},
    {"batch257", batch::start257},
    {"batch_fallback", batch::startFallback},
    {"stream_change", batch::startStreams},
    {"errors", errors::start},
    {"wrong_device", aborts::wrongDevice},
    {"not_device", aborts::notDevice},
    {"device_as_host", aborts::deviceAsHost},
    {"managed", aborts::managed},
    {"alloc_device", aborts::allocDevice},
    {"no_ops", aborts::noOps},
    {"ops_change", aborts::opsChange},
};

int main(int argc, char **argv) {
  for (int i = 1; i < argc; i++)
    if (strcmp(argv[i], "native") == 0) g_native = true;
  for (int i = 1; i < argc && g_start == nullptr; i++)
    for (const Case &c : kCases)
      if (strcmp(argv[i], c.name) == 0) {
        g_mode = c.name;
        g_start = c.start;
      }
  if (g_start == nullptr) {
    fprintf(stderr, "region_device_local: name a case:");
    for (const Case &c : kCases) fprintf(stderr, " %s", c.name);
    fprintf(stderr, " (and `native` for CmiDeviceOpsNative)\n");
    return 1;
  }
  g_noOps = strcmp(g_mode, "no_ops") == 0;
  g_base = g_native ? CmiDeviceOpsNative() : CmiDeviceOpsMock();
  if (g_base == nullptr) {
    fprintf(stderr, "region_device_local: this build has no CUDA or HIP\n");
    return 1;
  }
  g_ops = *g_base;
  g_ops.pointerDevice = wPointerDevice;
  g_ops.copyAsync = wCopyAsync;
  g_ops.copyBatchAsync = wCopyBatchAsync;
  g_ops.onComplete = wOnComplete;
  ConverseInit(argc, argv, (CmiStartFn)mymain, 0, 0);
  return 0;
}
