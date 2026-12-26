/***************************************************************
  Device regions within one process (conv-region.h, "Device memory").

  Runs under the mock device operations (CmiDeviceOpsMock: device memory is
  host memory on two devices, and a copy lands one scheduler iteration after
  it is issued), or, with the argument `native`, under CmiDeviceOpsNative in
  a CUDA or HIP build (on a node with two GPUs). The test installs a table
  that forwards to one of them, records each PE's completions with their
  stream and device and the copies issued there before each, and can hold
  completions back. With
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
               handler: one completion for 256 (and one for 1); one firing
               of a counter of N 256 (257) with every byte
    stream_change  puts on streams A A A B B A in one handler, A A in the
               next: completions for 3, 2, 1 and 2
    stream_order  a get and a put on a stream, each followed by work the
               test queues on the stream: that work sees the copy's result
    detach_inflight  a put without a counter, its completion held by the
               test's table, and a detach in the same handler; the owner's
               destroy of a CmiRegionAlloc region (called once the owner
               has the origin's registration), and freeDevice (once), wait
               for the release
    detach_inflight_create  the same over CmiRegionCreate: no freeDevice
    detach_inflight_all  the same with no detach, and the owner's destroy
               with CMI_DESTROY_DETACH_ALL
    mixed_batch  one batch with two counters, local counters, a 0-byte put,
               a get and a host region with a stream; then two held batches
               on streams A and B, released B first
    remote     two processes: from the other process, a device target's
               puts and gets go ahead, through the network without +ipc,
               through IPC with it, and staged through host memory under
               +nordma, and its puts count where they land; a host target's
               with a stream return CMI_REGION_EUNSUPPORTED
    stream_dev1  native only: a put on a stream of device 1, device 0
               current when its completion is recorded
    null_two_devices  in one handler, a put on the NULL stream with device
               0 current and one with device 1 current: two completions,
               one per device
    zero_dev   a 0-byte put on S0 with device 0 current, then a put on S1
               with device 1 current: the first completion is on device 0
    notify     CmiDeviceCopyNotify, with no region: on one PE, a copy from
               a pinned buffer (CmiDeviceStagingAcquire) to device memory and
               a 0-byte wait on stream S, then a 0-byte wait on T, in one
               handler; their completions held: S's batch has both entries
               (one completion, closed by T), no function runs and QD
               counts the three entries; released T's first, the functions
               run T, then S's in their order (under the mock), each with
               its entry still counted; the bytes are on the device; the
               pool gives the released buffer back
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
    ops_change      another table installed
    no_stage_members  a table without runtimeStream installed
    managed_host    managed memory given as CMI_MEM_HOST
    past_alloc      a device region whose last byte is past its allocation
    copy_fails      copyAsync fails
    no_ops_stream   a host put with a stream, no device operations
    notify_no_ops   CmiDeviceCopyNotify with no device operations installed
    device_src_host, device_dst_host  (error-checking builds) device memory
                    as src of a host put, or dst of a host get
  With `native`, every case exits 77 (skipped) where there are fewer than
  two devices.
 ****************************************************************/

#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "converse.h"
#include "conv-region.h"
#include "converse_config.h" // CMK_CUDA, CMK_HIP; converse.h does not include it

#if !defined(CMK_CUDA) || !defined(CMK_HIP)
#error "converse_config.h must define CMK_CUDA and CMK_HIP (0 or 1)"
#endif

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
// One recorded completion: the copies (of more than 0 bytes) issued on its
// stream and device since that pair's previous completion.
struct BatchCall {
  size_t k;
  void *stream;
  int dev;
};
static thread_local std::vector<BatchCall> t_batchCalls;
static thread_local std::vector<BatchCall> t_since; // per stream and device
static thread_local int t_copies = 0, t_completions = 0;
// While t_hold is set, completions are kept in t_held until released.
struct Held {
  void *stream;
  int dev;
  void (*fn)(void *);
  void *arg;
};
static thread_local bool t_hold = false;
static thread_local std::vector<Held> t_held;
static std::atomic<bool> g_failCopy{false};
static std::atomic<int> g_freed{0};
static std::atomic<const char *> g_managed{nullptr}; // reported as managed
static const size_t kManagedBytes = 64;
// [g_noneFrom, g_noneTo) is reported as not device memory
static std::atomic<const char *> g_noneFrom{nullptr}, g_noneTo{nullptr};

static int wPointerDevice(const void *p) {
  const char *c = (const char *)p;
  const char *m = g_managed.load();
  if (m != nullptr && c >= m && c < m + kManagedBytes) return CMI_DEVICE_MANAGED;
  if (c >= g_noneFrom.load() && c < g_noneTo.load()) return CMI_DEVICE_NONE;
  return g_base->pointerDevice(p);
}
static BatchCall &since(void *st, int dev) {
  for (BatchCall &b : t_since)
    if (b.stream == st && b.dev == dev) return b;
  t_since.push_back({0, st, dev});
  return t_since.back();
}
static int wCopyAsync(void *d, const void *s, size_t n, void *st) {
  if (g_failCopy.load()) return -1;
  int dev = g_base->copyAsync(d, s, n, st);
  if (dev >= 0 && n > 0) {
    t_copies++;
    since(st, dev).k++;
  }
  return dev;
}
static void wOnComplete(void *st, int dev, void (*fn)(void *), void *arg) {
  t_completions++;
  BatchCall &b = since(st, dev);
  t_batchCalls.push_back(b);
  b.k = 0;
  if (t_hold) t_held.push_back({st, dev, fn, arg});
  else g_base->onComplete(st, dev, fn, arg);
}
static void wFreeDevice(void *p) {
  g_freed++;
  g_base->freeDevice(p);
}
// Passes held completion i to the base table.
static void release(size_t i) {
  g_base->onComplete(t_held[i].stream, t_held[i].dev, t_held[i].fn,
                     t_held[i].arg);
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

// created minus processed in the other processes, as they reported it
static long g_qdElsewhere = 0;
static void balanced(const char *when) {
  if (g_created.load() + g_qdElsewhere != g_processed.load())
    fail("%s: QD created %ld, processed %ld (another process: %ld more "
         "created)", when, g_created.load(), g_processed.load(),
         g_qdElsewhere);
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
  int dev = g_base->copyAsync(dst, src, n, nullptr);
  if (dev < 0) fail("copyAsync");
  g_base->onComplete(nullptr, dev,
                     [](void *a) { *(std::atomic<bool> *)a = true; }, &done);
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

// Makes d this PE's current device: the runtime's under `native`, the
// mock's otherwise.
static void setDevice(int d) {
#if CMK_CUDA
  if (g_native) {
    if (cudaSetDevice(d) != cudaSuccess) fail("cudaSetDevice(%d)", d);
    return;
  }
#elif CMK_HIP
  if (g_native) {
    if (hipSetDevice(d) != hipSuccess) fail("hipSetDevice(%d)", d);
    return;
  }
#endif
  CmiDeviceOpsMockSetDevice(d);
}

// This PE's stream: NULL (the default stream) on PE 0.
static thread_local void *t_stream = nullptr;
static void *myStream() {
  if (CmiMyPe() != 0 && t_stream == nullptr) t_stream = makeStream(CmiMyPe());
  return t_stream;
}

// ----------------------------------------------------------- messages
enum Op { OP_PUT, OP_ACK, OP_DETACH, OP_GET, OP_GOT, OP_FINISHED,
          OP_DETACHED, OP_DESTROYED, OP_LANDED, OP_POLL, OP_RUN, OP_REPORT,
          OP_ATTACHED, OP_DESTROY, OP_RELEASE, OP_NEXT };
struct Msg {
  char core[CmiMsgHeaderSizeBytes];
  int op, round, from, a;
  CmiTarget t, t2;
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
// The origin (the last PE) issues puts 0 .. split-1 in one handler and the
// rest in the next; the owner (PE 0) asks it for its record once the
// counter fires.
int n, split;
std::vector<BatchCall> want; // the completions the origin must record
std::vector<void *> streams; // streams[i] for put i
CmiRegion r;
CmiCounter c;
CmiTarget t;
void *mem, *src;
const int kBytes = 16;
int dones;
void allDone(void *) {
  if (++dones == 2) pass("completions as expected, one firing, every byte checked");
}
void onRound(void *, CmiCounter) {
  for (int i = 0; i < n; i++)
    expectDev((char *)mem + i * kBytes, 1, i, 0, kBytes, "a put's bytes");
  sendMsg(npes() - 1, OP_REPORT);
}
void report() {
  bool same = t_batchCalls.size() == want.size();
  for (size_t i = 0; same && i < want.size(); i++)
    same = t_batchCalls[i].k == want[i].k &&
           t_batchCalls[i].stream == want[i].stream;
  if (!same) {
    char s[256] = "";
    for (auto &b : t_batchCalls)
      snprintf(s + strlen(s), sizeof(s) - strlen(s), " %zu@%p", b.k, b.stream);
    fail("completions:%s; expected %zu", s, want.size());
  }
  if (t_copies != n) fail("%d copies, expected %d", t_copies, n);
  CmiDetachTarget(t_o.att, nullptr, nullptr);
  sendMsg(0, OP_ACK);
}
void issue(int from, int to) {
  for (int i = from; i < to; i++)
    ok(CmiPut(t_o.att, i * kBytes, (char *)src + i * kBytes, kBytes, nullptr,
              nullptr, streams[i]),
       "CmiPut");
}
void on(Msg *m) {
  switch (m->op) {
  case OP_RUN:
    attOf(m);
    src = devAlloc((size_t)n * kBytes, 0);
    for (int i = 0; i < n; i++) fillDev((char *)src + i * kBytes, 1, i, 0, kBytes);
    t_batchCalls.clear();
    t_copies = 0;
    issue(0, split);
    if (split < n) sendMsg(CmiMyPe(), OP_NEXT);
    break;
  case OP_NEXT: issue(split, n); break;
  case OP_REPORT: report(); break;
  case OP_ACK:
    CmiRegionDestroy(r, 0, allDone, nullptr);
    CmiCounterDestroy(c, 0, allDone, nullptr);
    break;
  }
}
void begin() {
  g_on = on;
  mem = CmiRegionAlloc((size_t)n * kBytes, CMI_MEM_DEVICE, 0, 0, &r);
  c = CmiCounterCreate(n, CmiCounterActionFn(onRound, nullptr), 0);
  t = CmiTargetMake(r, CMI_PIECE_ALL, c);
  sendMsg(npes() - 1, OP_RUN, 0, &t);
}
// One stream for every put, in one handler.
void startN(int count) {
  n = split = count;
  void *s = makeStream(1);
  streams.assign(n, s);
  for (int done = 0; done < n; done += 256)
    want.push_back({(size_t)(n - done < 256 ? n - done : 256), s});
  begin();
}
void start256() { startN(256); }
void start257() { startN(257); }
// A A A B B A in one handler, A A in the next.
void startStreams() {
  void *A = makeStream(1), *B = makeStream(2);
  streams = {A, A, A, B, B, A, A, A};
  n = (int)streams.size();
  split = 6;
  want = {{3, A}, {2, B}, {1, A}, {2, A}};
  begin();
}
} // namespace batch

// ---------------------------------------------------------- stream_order
namespace order {
// The origin (the last PE) gets piece 0 and puts piece 1 on stream S, and
// queues on S, after each call, its own copy of the result and a completion
// that checks it: the region's copy ran before work queued after the call.
CmiRegion r;
CmiTarget t;
void *mem;
thread_local void *dst, *dst2, *src, *seen;
thread_local int checked;
void destroyed(void *) { pass("work queued on the stream after the call sees its copy"); }
void detached(void *) { sendMsg(0, OP_DETACHED); }
void seenBoth(void *) {
  if (++checked == 2) sendMsg(CmiMyPe(), OP_FINISHED);
}
void on(Msg *m) {
  switch (m->op) {
  case OP_RUN: {
    attOf(m);
    void *S = makeStream(7);
    dst = devAlloc(kPiece, 0);
    dst2 = devAlloc(kPiece, 0);
    src = devAlloc(kPiece, 0);
    seen = devAlloc(kPiece, 0);
    fillDev(src, 4, 0, 0, kPiece);
    ok(CmiGet(dst, kPiece, nullptr, t_o.att, 0, nullptr, S), "CmiGet");
    int d = g_base->copyAsync(dst2, dst, kPiece, S);
    if (d < 0) fail("copyAsync");
    g_base->onComplete(S, d, seenBoth, nullptr);
    ok(CmiPut(t_o.att, kPiece, src, kPiece, nullptr, nullptr, S), "CmiPut");
    d = g_base->copyAsync(seen, (char *)mem + kPiece, kPiece, S);
    if (d < 0) fail("copyAsync");
    g_base->onComplete(S, d, seenBoth, nullptr);
    break;
  }
  case OP_FINISHED:
    expectDev(dst2, 3, 0, 0, kPiece, "the get's data, copied on its stream");
    expectDev(seen, 4, 0, 0, kPiece, "the put's data, copied on its stream");
    CmiDetachTarget(t_o.att, detached, nullptr);
    t_o.att = nullptr;
    break;
  case OP_DETACHED: CmiRegionDestroy(r, 0, destroyed, nullptr); break;
  }
}
void start() {
  g_on = on;
  mem = CmiRegionAlloc(2 * kPiece, CMI_MEM_DEVICE, 0, 0, &r);
  fillDev(mem, 3, 0, 0, kPiece);
  t = CmiTargetMake(r, CMI_PIECE_ALL, nullptr);
  sendMsg(npes() - 1, OP_RUN, 0, &t);
}
} // namespace order

// -------------------------------------------------------- detach_inflight
namespace inflight {
// The origin (the last PE) puts without a counter, its completion held, and
// detaches in the same handler (or, with CMI_DESTROY_DETACH_ALL, does not
// detach); the owner destroys the region. Neither the destroy's done nor
// freeDevice may run while the completion is held.
// The owner destroys only once it has the origin's registration, which the
// API does not report: the origin attaches to the region and to probe
// counter P in one CmiAttachTargets call (one registration message, applied
// in one handler), and detaches from P with a done callback; the owner then
// destroys P, which completes only once that registration has been applied
// (a notice applied first leaves P's balance at -1).
bool created, all;
CmiRegion r;
CmiCounter P;
CmiTarget t, tp;
void *mem;
int polls;
bool destroyedYet;
thread_local void *src;
void destroyed(void *) {
  destroyedYet = true;
  int want = created ? 0 : 1;
  if (polls < 20) fail("the destroy completed while the put was held");
  if (g_freed.load() != want)
    fail("freeDevice ran %d times, expected %d", g_freed.load(), want);
  if (created) {
    expectDev(mem, 9, 0, 0, kPiece, "the put's data");
    g_base->freeDevice(mem);
  }
  pass("the destroy and freeDevice waited for the held copy");
}
void on(Msg *m) {
  switch (m->op) {
  case OP_RUN: {
    CmiTarget both[2] = {m->t, m->t2};
    CmiAttachment out[2];
    CmiAttachTargets(both, 2, out);
    t_o.att = out[0];
    src = devAlloc(kPiece, 0);
    fillDev(src, 9, 0, 0, kPiece);
    CmiDetachTarget(out[1], [](void *) { sendMsg(0, OP_ATTACHED); }, nullptr);
    break;
  }
  case OP_ATTACHED:
    CmiCounterDestroy(P, 0, [](void *) { sendMsg(npes() - 1, OP_PUT); }, nullptr);
    break;
  case OP_PUT:
    // held until the release: recorded at the end of this handler
    t_hold = true;
    ok(CmiPut(t_o.att, 0, src, kPiece, nullptr, nullptr, myStream()), "CmiPut");
    if (!all) {
      CmiDetachTarget(t_o.att, nullptr, nullptr);
      t_o.att = nullptr;
    }
    sendMsg(0, OP_DESTROY);
    break;
  case OP_DESTROY:
    CmiRegionDestroy(r, all ? CMI_DESTROY_DETACH_ALL : 0, destroyed, nullptr);
    sendMsg(0, OP_POLL);
    break;
  case OP_POLL:
    if (destroyedYet || g_freed.load() != 0)
      fail("the destroy completed, or freeDevice ran, while the put was held");
    if (++polls < 20) sendMsg(0, OP_POLL);
    else sendMsg(npes() - 1, OP_RELEASE);
    break;
  case OP_RELEASE:
    t_hold = false;
    if (t_held.size() != 1) fail("%zu completions held, expected 1", t_held.size());
    release(0);
    t_held.clear();
    if (all) {
      CmiDetachTarget(t_o.att, nullptr, nullptr);
      t_o.att = nullptr;
    }
    break;
  }
}
void begin(bool create, bool detachAll) {
  created = create;
  all = detachAll;
  g_on = on;
  if (created) {
    mem = devAlloc(kPiece, 0);
    r = CmiRegionCreate(mem, kPiece, CMI_MEM_DEVICE, 0, 0);
  } else {
    mem = CmiRegionAlloc(kPiece, CMI_MEM_DEVICE, 0, 0, &r);
  }
  t = CmiTargetMake(r, CMI_PIECE_ALL, nullptr);
  P = CmiCounterCreate(1, CmiCounterActionNone(), 0);
  tp = CmiTargetMake(nullptr, CMI_PIECE_ALL, P);
  Msg *m = (Msg *)CmiAlloc(sizeof(Msg));
  memset((char *)m + CmiMsgHeaderSizeBytes, 0, sizeof(Msg) - CmiMsgHeaderSizeBytes);
  m->op = OP_RUN;
  m->t = t;
  m->t2 = tp;
  CmiSetHandler(m, CpvAccess(msgIdx));
  CmiSyncSendAndFree(npes() - 1, sizeof(Msg), m);
}
void startAlloc() { begin(false, false); }
void startCreate() { begin(true, false); }
void startAll() { begin(false, true); }
} // namespace inflight

// ------------------------------------------------------------ mixed_batch
namespace mixed {
// One handler of the origin (the last PE), one stream, one batch: puts into
// counters c1 (an action; one of its puts has 0 bytes) and c2 (none), one
// of them into a host region, with local counter L1; a get with L2. Then
// two puts on streams A and B, completions held and released B first.
CmiRegion rd, rh;
CmiCounter c1, c2, c3, c4;
void *dmem, *hmem;
int fired1, dones;
thread_local CmiAttachment a1, a0, a2, ah, a3, a4;
thread_local CmiCounter L1, L2;
thread_local void *src, *dst;
void onC1(void *, CmiCounter) { fired1++; }
void allDone(void *) {
  if (++dones == 6) pass("one batch of mixed entries; held batches released in reverse order");
}
void on(Msg *m);
void issueMixed() {
  void *S = makeStream(5);
  src = devAlloc(3 * kPiece, 0);
  dst = devAlloc(kPiece, 1);
  for (int i = 0; i < 3; i++) fillDev((char *)src + i * kPiece, 11, i, 0, kPiece);
  L1 = CmiCounterCreate(4, CmiCounterActionNone(), 0);
  L2 = CmiCounterCreate(1, CmiCounterActionNone(), 0);
  t_batchCalls.clear();
  t_copies = 0;
  ok(CmiPut(a1, 0, src, kPiece, nullptr, L1, S), "CmiPut c1");
  ok(CmiPut(a0, 0, src, 0, nullptr, L1, S), "a 0-byte CmiPut");
  ok(CmiPut(a2, 0, (char *)src + kPiece, kPiece, nullptr, L1, S), "CmiPut c2");
  ok(CmiPut(ah, 0, (char *)src + 2 * kPiece, kPiece, nullptr, L1, S),
     "CmiPut into a host region with a stream");
  ok(CmiGet(dst, kPiece, nullptr, a1, 0, L2, S), "CmiGet");
  sendMsg(CmiMyPe(), OP_POLL, 1);
}
void issueHeld() {
  void *A = makeStream(8), *B = makeStream(9);
  // held until the release: A's completion, recorded at B's put, and B's,
  // recorded at the end of this handler
  t_hold = true;
  ok(CmiPut(a3, 0, src, 16, nullptr, nullptr, A), "CmiPut on A");
  ok(CmiPut(a4, 16, src, 16, nullptr, nullptr, B), "CmiPut on B");
  sendMsg(CmiMyPe(), OP_RELEASE, 0);
}
void on(Msg *m) {
  switch (m->op) {
  case OP_RUN: {
    // the owner's targets come in six messages; m->a says which this is
    static thread_local CmiTarget got[6];
    static thread_local int ngot;
    got[m->a] = m->t;
    if (++ngot < 6) break;
    a1 = CmiAttachTarget(&got[0]);
    a0 = CmiAttachTarget(&got[1]);
    a2 = CmiAttachTarget(&got[2]);
    ah = CmiAttachTarget(&got[3]);
    a3 = CmiAttachTarget(&got[4]);
    a4 = CmiAttachTarget(&got[5]);
    issueMixed();
    break;
  }
  case OP_POLL:
    // round 1: the mixed batch; round 2: the held puts
    if (m->round == 1) {
      if (CmiCounterValue(L1) > 0 || CmiCounterValue(L2) > 0) {
        sendMsg(CmiMyPe(), OP_POLL, 1);
        break;
      }
      expectDev(dst, 11, 0, 0, kPiece, "the get's data");
      if (t_batchCalls.size() != 1 || t_batchCalls[0].k != 4)
        fail("%zu completions, the first of %zu copies; expected 1 of 4",
             t_batchCalls.size(), t_batchCalls.empty() ? 0 : t_batchCalls[0].k);
      sendMsg(0, OP_REPORT, 1);
    }
    break;
  case OP_REPORT:
    // owner: the mixed batch's counters
    if (fired1 != 1 || CmiCounterValue(c2) > 0) {
      sendMsg(0, OP_REPORT, 1);
      break;
    }
    expectDev(dmem, 11, 0, 0, kPiece, "c1's piece");
    expectDev((char *)dmem + 2 * kPiece, 11, 1, 0, kPiece, "c2's piece");
    for (int i = 0; i < kPiece; i++)
      if (((unsigned char *)hmem)[i] != pat(11, 2, i)) fail("host region byte %d", i);
    sendMsg(npes() - 1, OP_NEXT);
    break;
  case OP_NEXT: issueHeld(); break;
  case OP_RELEASE:
    // m->a: 0 nothing released yet, 1 B released, 2 both
    if (m->a == 0) {
      t_hold = false;
      if (t_held.size() != 2) fail("%zu completions held, expected 2", t_held.size());
      release(1);
      sendMsg(0, OP_LANDED, 1);
    } else {
      release(0);
      t_held.clear();
      sendMsg(0, OP_LANDED, 2);
    }
    break;
  case OP_LANDED:
    // owner: after B's release c4 fires and c3 does not; after A's, c3
    if (m->round == 1) {
      if (CmiCounterValue(c4) > 0) {
        sendMsg(0, OP_LANDED, 1);
        break;
      }
      if (CmiCounterValue(c3) != 1) fail("c3 is %d before A's release", CmiCounterValue(c3));
      sendMsg(npes() - 1, OP_RELEASE, 0, nullptr, 1);
    } else {
      if (CmiCounterValue(c3) > 0) {
        sendMsg(0, OP_LANDED, 2);
        break;
      }
      expectDev((char *)dmem + kPiece, 11, 0, 0, 16, "A's put");
      expectDev((char *)dmem + kPiece + 16, 11, 0, 0, 16, "B's put");
      sendMsg(npes() - 1, OP_DETACH);
    }
    break;
  case OP_DETACH: {
    CmiAttachment all[6] = {a1, a0, a2, ah, a3, a4};
    CmiDetachTargets(all, 6, [](void *) { sendMsg(0, OP_ACK); }, nullptr);
    break;
  }
  case OP_ACK:
    CmiRegionDestroy(rd, 0, allDone, nullptr);
    CmiRegionDestroy(rh, 0, allDone, nullptr);
    CmiCounterDestroy(c1, 0, allDone, nullptr);
    CmiCounterDestroy(c2, 0, allDone, nullptr);
    CmiCounterDestroy(c3, 0, allDone, nullptr);
    CmiCounterDestroy(c4, 0, allDone, nullptr);
    break;
  }
}
void start() {
  g_on = on;
  dmem = CmiRegionAlloc(4 * kPiece, CMI_MEM_DEVICE, 0, 0, &rd);
  hmem = CmiRegionAlloc(kPiece, CMI_MEM_HOST, 0, 0, &rh);
  CmiRegionAddPiece(rd, 0, kPiece, nullptr, 0);          // 0: c1
  CmiRegionAddPiece(rd, kPiece, kPiece, nullptr, 0);     // 1: c3, c4
  CmiRegionAddPiece(rd, 2 * kPiece, kPiece, nullptr, 0); // 2: c2
  CmiRegionAddPiece(rd, 3 * kPiece, kPiece, nullptr, 0); // 3: the 0-byte put
  c1 = CmiCounterCreate(2, CmiCounterActionFn(onC1, nullptr), 0);
  c2 = CmiCounterCreate(2, CmiCounterActionNone(), 0);
  c3 = CmiCounterCreate(1, CmiCounterActionNone(), 0);
  c4 = CmiCounterCreate(1, CmiCounterActionNone(), 0);
  CmiTarget t[6] = {CmiTargetMake(rd, 0, c1), CmiTargetMake(rd, 3, c1),
                    CmiTargetMake(rd, 2, c2), CmiTargetMake(rh, CMI_PIECE_ALL, c2),
                    CmiTargetMake(rd, 1, c3), CmiTargetMake(rd, 1, c4)};
  for (int i = 0; i < 6; i++) sendMsg(npes() - 1, OP_RUN, 0, &t[i], i);
}
} // namespace mixed

// ----------------------------------------------------------------- remote
namespace remote {
// Two processes: the owner (PE 0) makes a device region and a host region
// from CmiRegionAlloc, both with counter c; a PE of the other process
// attaches to both. The device ones go ahead, through the network without
// +ipc, through the mock's IPC mapping with it, and staged through host
// memory under +nordma (region_device_mixed tests every path): the two puts
// count on c where they land, and each is in flight until its local
// completion, which the detach waits for. Host ones with a stream are
// refused in every run.
CmiRegion rd, rh;
CmiCounter c;
int dones;
void allDone(void *) {
  if (++dones == 3) pass("device targets and streams from another process");
}
void check(int got, bool ipc, const char *what) {
  int want = ipc ? CMI_REGION_OK : CMI_REGION_EUNSUPPORTED;
  if (got != want) fail("%s returned %d, expected %d", what, got, want);
}
void on(Msg *m) {
  switch (m->op) {
  case OP_RUN: {
    CmiAttachment ad = CmiAttachTarget(&m->t), ah = CmiAttachTarget(&m->t2);
    static char host[64];
    void *dev = devAlloc(64, 0);
    void *s = makeStream(3);
    check(CmiPut(ad, 0, dev, 64, nullptr, nullptr, nullptr), true,
          "a device put");
    check(CmiPut(ad, 0, host, 64, nullptr, nullptr, s), true,
          "a device put with a stream");
    check(CmiGet(dev, 64, nullptr, ad, 0, nullptr, nullptr), true,
          "a device get");
    check(CmiPut(ah, 0, host, 64, nullptr, nullptr, s), false,
          "a host put with a stream");
    check(CmiGet(host, 64, nullptr, ah, 0, nullptr, s), false,
          "a host get with a stream");
    if (CmiAttachmentInFlight(ad) != 3 || CmiAttachmentInFlight(ah) != 0) {
      fail("in flight: %d and %d, expected 3 and 0", CmiAttachmentInFlight(ad),
           CmiAttachmentInFlight(ah));
    }
    CmiAttachment both[2] = {ad, ah};
    // the notices waited for every transfer: this process's QD counts are
    // final (a put through the network is processed where it lands)
    CmiDetachTargets(both, 2,
                     [](void *) { sendMsg(0, OP_DETACHED,
                                          (int)(g_created - g_processed),
                                          nullptr); },
                     nullptr);
    break;
  }
  case OP_DETACHED: {
    // a put through the network is counted where it lands, which may come
    // after the notice: checked again at the next message
    int want = 3;
    if (CmiCounterValue(c) > want) {
      sendMsg(0, OP_DETACHED, m->round, nullptr, m->a);
      break;
    }
    if (CmiCounterValue(c) != want)
      fail("the counter is %d, expected %d", CmiCounterValue(c), want);
    g_qdElsewhere = m->round;
    CmiRegionDestroy(rd, 0, allDone, nullptr);
    CmiRegionDestroy(rh, 0, allDone, nullptr);
    CmiCounterDestroy(c, 0, allDone, nullptr);
    break;
  }
  }
}
void start() {
  g_on = on;
  if (CmiNumNodes() < 2) fail("needs two processes");
  CmiRegionAlloc(64, CMI_MEM_DEVICE, 0, 0, &rd);
  CmiRegionAlloc(64, CMI_MEM_HOST, 0, 0, &rh);
  c = CmiCounterCreate(5, CmiCounterActionNone(), 0);
  Msg *m = (Msg *)CmiAlloc(sizeof(Msg));
  memset((char *)m + CmiMsgHeaderSizeBytes, 0, sizeof(Msg) - CmiMsgHeaderSizeBytes);
  m->op = OP_RUN;
  m->t = CmiTargetMake(rd, CMI_PIECE_ALL, c);
  m->t2 = CmiTargetMake(rh, CMI_PIECE_ALL, c);
  CmiSetHandler(m, CpvAccess(msgIdx));
  CmiSyncSendAndFree(CmiNodeFirst(1), sizeof(Msg), m);
}
} // namespace remote

// ------------------------------------------------------------- stream_dev1
namespace dev1 {
// Native only: a put into a region of device 0 on a stream of device 1,
// with device 1 current at the call and device 0 current when the batch's
// completion is recorded (at the end of the handler).
CmiRegion r;
CmiCounter c;
void *mem;
thread_local void *src;
int dones;
void allDone(void *) {
  if (++dones == 2) pass("a completion recorded on the stream's device");
}
void onRound(void *, CmiCounter) {
  expectDev(mem, 6, 0, 0, kPiece, "the put's data");
  sendMsg(npes() - 1, OP_DETACH);
}
void on(Msg *m) {
  switch (m->op) {
  case OP_RUN: {
    attOf(m);
    src = devAlloc(kPiece, 1);
    fillDev(src, 6, 0, 0, kPiece);
    setDevice(1);
    void *s = makeStream(1);
    ok(CmiPut(t_o.att, 0, src, kPiece, nullptr, nullptr, s), "CmiPut");
    setDevice(0);
    break;
  }
  case OP_DETACH:
    CmiDetachTarget(t_o.att, [](void *) { sendMsg(0, OP_ACK); }, nullptr);
    t_o.att = nullptr;
    break;
  case OP_ACK:
    CmiRegionDestroy(r, 0, allDone, nullptr);
    CmiCounterDestroy(c, 0, allDone, nullptr);
    break;
  }
}
void start() {
  g_on = on;
  mem = CmiRegionAlloc(kPiece, CMI_MEM_DEVICE, 0, 0, &r);
  c = CmiCounterCreate(1, CmiCounterActionFn(onRound, nullptr), 0);
  CmiTarget t = CmiTargetMake(r, CMI_PIECE_ALL, c);
  sendMsg(npes() - 1, OP_RUN, 0, &t);
}
} // namespace dev1

// ------------------------------------------ null_two_devices, zero_dev
namespace devswitch {
// The origin (the last PE) puts into r0 (device 0, counter c0) with device 0
// current, then into r1 (device 1, counter c1) with device 1 current, in one
// handler: on the NULL stream, which is a different stream on each device
// (null_two_devices), or 0 bytes on S0 and then on S1 (zero_dev). Each put
// must have a completion of its own, on its device.
bool zero;
CmiRegion r0, r1;
CmiCounter c0, c1;
void *mem0, *mem1;
int fired, dones;
thread_local CmiAttachment a0, a1;
thread_local void *S0, *S1;
void allDone(void *) {
  if (++dones == 4) pass("one completion per stream and device");
}
void onFired(void *, CmiCounter) {
  if (++fired < 2) return;
  if (!zero) expectDev(mem0, 12, 0, 0, kPiece, "r0's put");
  expectDev(mem1, 12, 1, 0, kPiece, "r1's put");
  sendMsg(npes() - 1, OP_REPORT);
}
void on(Msg *m) {
  switch (m->op) {
  case OP_RUN: {
    a0 = CmiAttachTarget(&m->t);
    a1 = CmiAttachTarget(&m->t2);
    void *src0 = devAlloc(kPiece, 0), *src1 = devAlloc(kPiece, 1);
    fillDev(src0, 12, 0, 0, kPiece);
    fillDev(src1, 12, 1, 0, kPiece);
    setDevice(1);
    S1 = zero ? makeStream(11) : nullptr;
    setDevice(0);
    S0 = zero ? makeStream(10) : nullptr;
    t_batchCalls.clear();
    ok(CmiPut(a0, 0, src0, zero ? 0 : kPiece, nullptr, nullptr, S0), "CmiPut on device 0");
    setDevice(1);
    ok(CmiPut(a1, 0, src1, kPiece, nullptr, nullptr, S1), "CmiPut on device 1");
    setDevice(0);
    break;
  }
  case OP_REPORT: {
    size_t k0 = zero ? 0 : 1;
    if (t_batchCalls.size() != 2 || t_batchCalls[0].k != k0 ||
        t_batchCalls[0].stream != S0 || t_batchCalls[0].dev != 0 ||
        t_batchCalls[1].k != 1 || t_batchCalls[1].stream != S1 ||
        t_batchCalls[1].dev != 1) {
      char s[256] = "";
      for (auto &b : t_batchCalls)
        snprintf(s + strlen(s), sizeof(s) - strlen(s), " %zu@%p/%d", b.k,
                 b.stream, b.dev);
      fail("completions:%s; expected %zu@%p/0 1@%p/1", s, k0, S0, S1);
    }
    CmiAttachment both[2] = {a0, a1};
    CmiDetachTargets(both, 2, [](void *) { sendMsg(0, OP_ACK); }, nullptr);
    break;
  }
  case OP_ACK:
    CmiRegionDestroy(r0, 0, allDone, nullptr);
    CmiRegionDestroy(r1, 0, allDone, nullptr);
    CmiCounterDestroy(c0, 0, allDone, nullptr);
    CmiCounterDestroy(c1, 0, allDone, nullptr);
    break;
  }
}
void begin(bool zeroBytes) {
  zero = zeroBytes;
  g_on = on;
  mem0 = CmiRegionAlloc(kPiece, CMI_MEM_DEVICE, 0, 0, &r0);
  mem1 = CmiRegionAlloc(kPiece, CMI_MEM_DEVICE, 1, 0, &r1);
  c0 = CmiCounterCreate(1, CmiCounterActionFn(onFired, nullptr), 0);
  c1 = CmiCounterCreate(1, CmiCounterActionFn(onFired, nullptr), 0);
  Msg *m = (Msg *)CmiAlloc(sizeof(Msg));
  memset((char *)m + CmiMsgHeaderSizeBytes, 0, sizeof(Msg) - CmiMsgHeaderSizeBytes);
  m->op = OP_RUN;
  m->t = CmiTargetMake(r0, CMI_PIECE_ALL, c0);
  m->t2 = CmiTargetMake(r1, CMI_PIECE_ALL, c1);
  CmiSetHandler(m, CpvAccess(msgIdx));
  CmiSyncSendAndFree(npes() - 1, sizeof(Msg), m);
}
void startNull() { begin(false); }
void startZero() { begin(true); }
} // namespace devswitch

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
void managedHost() {
  void *p = devAlloc(kManagedBytes, 0);
  g_managed = (const char *)p;
  CmiRegionCreate(p, kManagedBytes, CMI_MEM_HOST, 0, 0);
  fail("not refused");
}
void pastAlloc() {
  // the allocation's 64 bytes and, past them, memory reported as not
  // device memory
  char *p = (char *)devAlloc(64, 0);
  g_noneFrom = p + 64;
  g_noneTo = p + 128;
  CmiRegionCreate(p, 128, CMI_MEM_DEVICE, 0, 0);
  fail("not refused");
}
// a put through attachment a of a fresh region of kind kind on PE 0
CmiAttachment fresh(CmiMemKind kind) {
  CmiRegion r;
  CmiRegionAlloc(64, kind, 0, 0, &r);
  CmiTarget t = CmiTargetMake(r, CMI_PIECE_ALL, nullptr);
  return CmiAttachTarget(&t);
}
void copyFails() {
  CmiAttachment a = fresh(CMI_MEM_DEVICE);
  g_failCopy = true;
  (void)CmiPut(a, 0, devAlloc(64, 0), 64, nullptr, nullptr, nullptr);
  fail("not refused");
}
void noOpsStream() {
  CmiAttachment a = fresh(CMI_MEM_HOST);
  static char src[64];
  (void)CmiPut(a, 0, src, 64, nullptr, nullptr, (void *)src);
  fail("not refused");
}
void deviceSrcHost() {
  CmiAttachment a = fresh(CMI_MEM_HOST);
  (void)CmiPut(a, 0, devAlloc(64, 0), 64, nullptr, nullptr, nullptr);
  fail("not refused");
}
void deviceDstHost() {
  CmiAttachment a = fresh(CMI_MEM_HOST);
  (void)CmiGet(devAlloc(64, 1), 64, nullptr, a, 0, nullptr, nullptr);
  fail("not refused");
}
CmiDeviceOps partial;
void noStageMembers() { // installs no table first (g_noOps)
  partial = g_ops;
  partial.runtimeStream = nullptr;
  CmiRegionSetDeviceOps(&partial);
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

// ---------------------------------------------------------------- notify
namespace notify {
thread_local void *S, *T, *mem, *pin;
thread_local int devS, devT;
thread_local std::vector<int> ran; // the tags of the functions run, in order
void ranFn(void *arg) {
  int tag = (int)(intptr_t)arg;
  if (g_created.load() - g_processed.load() < 1)
    fail("function %d: its entry is no longer counted for QD", tag);
  if (tag == 1 && !g_native && memcmp(mem, pin, kPiece) != 0)
    fail("function 1 ran before its copy landed");
  ran.push_back(tag);
  if (ran.size() == 3) sendMsg(CmiMyPe(), OP_FINISHED);
}
void on(Msg *m) {
  switch (m->op) {
  case OP_RUN:
    S = makeStream(1);
    T = makeStream(2);
    mem = devAlloc(kPiece, 0);
    pin = CmiDeviceStagingAcquire(kPiece);
    for (int i = 0; i < kPiece; i++) ((unsigned char *)pin)[i] = pat(5, 0, i);
    t_batchCalls.clear();
    t_hold = true;
    devS = CmiDeviceCopyNotify(mem, pin, kPiece, S, ranFn, (void *)1);
    CmiDeviceCopyNotify(nullptr, nullptr, 0, S, ranFn, (void *)2);
    devT = CmiDeviceCopyNotify(nullptr, nullptr, 0, T, ranFn, (void *)3);
    if (devS != 0 || devT != 0) fail("devices %d and %d, expected 0", devS, devT);
    sendMsg(CmiMyPe(), OP_NEXT);
    break;
  case OP_NEXT: // the scheduler has recorded T's batch since
    if (!ran.empty()) fail("%zu functions ran before their completions", ran.size());
    if (t_held.size() != 2 || t_batchCalls.size() != 2 || t_batchCalls[0].stream != S ||
        t_batchCalls[0].k != 1 || t_batchCalls[1].stream != T || t_batchCalls[1].k != 0)
      fail("%zu completions held, %zu recorded; expected S's with 1 copy, then T's",
           t_held.size(), t_batchCalls.size());
    if (g_created.load() - g_processed.load() != 3)
      fail("QD: %ld entries counted, expected 3", g_created.load() - g_processed.load());
    t_hold = false;
    release(1);
    release(0);
    t_held.clear();
    break;
  case OP_FINISHED: {
    int at[4] = {0, 0, 0, 0}; // each tag's position
    for (int i = 0; i < 3; i++) at[ran[i]] = i;
    // S's in their order; under the mock T's, released first, first
    if (at[1] > at[2] || (!g_native && at[3] != 0))
      fail("the functions ran %d %d %d", ran[0], ran[1], ran[2]);
    expectDev(mem, 5, 0, 0, kPiece, "the copy's bytes");
    CmiDeviceStagingRelease(pin, kPiece);
    void *again = CmiDeviceStagingAcquire(kPiece);
    if (again != pin) fail("the pool gave %p, not the released %p", again, pin);
    CmiDeviceStagingRelease(again, kPiece);
    sendMsg(0, OP_ACK);
    break;
  }
  case OP_ACK: pass("functions at their batches' completions, QD counted"); break;
  }
}
void start() {
  g_on = on;
  sendMsg(npes() - 1, OP_RUN);
}
void noOps() {
  CmiDeviceCopyNotify(nullptr, nullptr, 0, nullptr, ranFn, nullptr);
  fail("not refused");
}
} // namespace notify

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
    {"stream_change", batch::startStreams},
    {"stream_order", order::start},
    {"detach_inflight", inflight::startAlloc},
    {"detach_inflight_create", inflight::startCreate},
    {"detach_inflight_all", inflight::startAll},
    {"mixed_batch", mixed::start},
    {"remote", remote::start},
    {"stream_dev1", dev1::start},
    {"null_two_devices", devswitch::startNull},
    {"zero_dev", devswitch::startZero},
    {"errors", errors::start},
    {"notify", notify::start},
    {"notify_no_ops", notify::noOps},
    {"wrong_device", aborts::wrongDevice},
    {"not_device", aborts::notDevice},
    {"device_as_host", aborts::deviceAsHost},
    {"managed", aborts::managed},
    {"alloc_device", aborts::allocDevice},
    {"no_ops", aborts::noOps},
    {"ops_change", aborts::opsChange},
    {"no_stage_members", aborts::noStageMembers},
    {"managed_host", aborts::managedHost},
    {"past_alloc", aborts::pastAlloc},
    {"copy_fails", aborts::copyFails},
    {"no_ops_stream", aborts::noOpsStream},
    {"device_src_host", aborts::deviceSrcHost},
    {"device_dst_host", aborts::deviceDstHost},
};

int main(int argc, char **argv) {
  for (int i = 1; i < argc; i++) {
    if (strcmp(argv[i], "native") == 0) g_native = true;
  }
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
  g_noOps = strcmp(g_mode, "no_ops") == 0 ||
            strcmp(g_mode, "no_ops_stream") == 0 ||
            strcmp(g_mode, "no_stage_members") == 0 ||
            strcmp(g_mode, "notify_no_ops") == 0;
  if (g_start == remote::start) g_on = remote::on; // every process
  g_base = g_native ? CmiDeviceOpsNative() : CmiDeviceOpsMock();
  if (g_base == nullptr) {
    fprintf(stderr, "region_device_local: this build has no CUDA or HIP\n");
    return 1;
  }
  int devices = 2;
#if CMK_CUDA
  if (g_native && cudaGetDeviceCount(&devices) != cudaSuccess) devices = 0;
#elif CMK_HIP
  if (g_native && hipGetDeviceCount(&devices) != hipSuccess) devices = 0;
#endif
  if (devices < 2) {
    printf("region_device_local: %d devices; the cases need 2 (skipped)\n", devices);
    return 77;
  }
  g_ops = *g_base;
  g_ops.pointerDevice = wPointerDevice;
  g_ops.copyAsync = wCopyAsync;
  g_ops.onComplete = wOnComplete;
  g_ops.freeDevice = wFreeDevice;
  ConverseInit(argc, argv, (CmiStartFn)mymain, 0, 0);
  return 0;
}
