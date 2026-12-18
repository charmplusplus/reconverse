/***************************************************************
  Device regions with origins in every locality (conv-region.h, "Device
  memory"): PE 0 owns the regions and counters, and the origins are PE 0,
  the other PEs of its process, and the PEs of the other processes, which
  reach a device region through a CUDA or HIP IPC mapping (+ipc), through
  the network (a put with signal or an RDMA get, issued once the stream's
  work has completed), or, where the network has no such transfer (+nordma,
  LCW, +lci_no_put_signal), staged through host memory (the put and
  get messages, through pinned buffers), or, where none of these exists, get
  CMI_REGION_EUNSUPPORTED from every device put and get (the fallback).

  Runs under the mock device operations (CmiDeviceOpsMock), or, with the
  argument `native`, under CmiDeviceOpsNative in a CUDA or HIP build. The
  test installs a table that forwards to one of them; it counts IPC opens,
  can make the open fail (open_fail), the export fail (no_export, or
  past_alloc: the owner's allocation ends one byte before the region), each
  process's device keys differ (hide_device: the owner's device is not
  visible), or the other processes' tables have no IPC open and close
  (no_ipc_ops) or no allocationBase and allocationId (no_reg_ops: no
  network path for device memory), and can hold completions back. It
  counts the copies into and out of the pinned buffers it allocated
  (allocPinned), and their allocations and frees. PE p uses device
  (process + rank) % devices, and a stream of its own (PE 0 the NULL
  stream). The argument names the case; it prints "<case> PASS" or aborts.
  Every passing case ends with the QD hook's counts, summed over the
  processes, balanced.

  The path origins in other processes take: expect=ipc, expect=network,
  expect=staged (puts and gets), expect=fallback,
  expect=mixed_paths (IPC on the owner's host, except
  the process named by open_fail=N, whose opens fail; the network from
  other hosts and from that process), expect=any (any path, per process); by default ipc where the run has +ipc and none of open_fail,
  no_export, past_alloc, hide_device, no_ipc_ops and +region_device_ipc off
  is given, staged under +nordma, fallback under no_reg_ops, else network.
  Each origin checks the path it took (network: its process holds no IPC
  mapping). At the end, staged runs check the pinned buffers' copies: one
  into a buffer at each origin and one out of it at the owner per staged
  put, the reverse per staged get into device memory, at least one, and
  none in any other run. An origin that
  falls back checks that a put and a get return CMI_REGION_EUNSUPPORTED,
  that nothing is in flight, and that its process holds no IPC mapping.
  The table also counts flushRemoteWrites: where a counter's round had a
  contribution through the network, its firing flushed the region's device
  once (none with no_flush, a table with no flushRemoteWrites, and none for
  rounds fed only by copies within the process or through IPC).

    mixed      a piece per PE and one counter: every origin that has a path
               puts into its piece every round from device memory, 1 byte
               to 64 KiB; every byte checked every round; each round fires
               once; each origin's local counter sees every put. A second
               device region (attached, not written) makes a second
               registration: with IPC, two mappings per process, both
               closed when the detach callbacks run; with open_fail, one
               open attempt per device region and process (a failed open
               is not remembered).
               region=host (one process): the region is host memory from
               CmiRegionAlloc, the source device memory on a stream
    get        every origin reads the next PE's piece at four sizes and
               offsets into device memory, and a fifth range into host
               memory with its stream
    nocounter  puts without a counter, rounds= of them per origin, each
               waiting for its local counter; the region's landed count
               shows the other processes' puts, and flushes the region's
               device when it counts network puts (none otherwise), and its
               destroy, on the origins' detach callbacks' messages, waits
               for them all
    two_regions  two regions in one allocation: their targets carry equal
               IPC handles; an origin of the last
               process attaches to both, which share one mapping; it stays
               open after the first detach and is closed by the second
    refcount   rounds= cycles: the owner allocates a region, an origin of
               the last process attaches, puts and detaches in one handler
               (the copy in flight at the detach), and its detach callback
               finds no mapping; the owner checks the data and destroys
               the region, and the next region usually has the same
               address. With IPC every cycle opens a mapping of its own
    detach_all the owner destroys with CMI_DESTROY_DETACH_ALL while an
               origin's puts are held in flight (two processes); the
               destroy completes only after their release, with every byte
               in place, and the origin's mapping is closed
    qd         a counter with no action, fed by every origin's put; QD
               counts each device copy from issue to completion
    sequence   E3's stress: an origin of the last process puts round r
               into a piece of bytes= (default 1 MiB), every 64-bit word r,
               rounds= times; native with a kernel (a CUDA or HIP build):
               the origin's source is written by a kernel on the put's own
               stream, and the owner's action runs a kernel that counts the
               words that are not r; otherwise host loops. Fails on any
               word that is not r
    local_order  an origin of the last process puts round r, sizes 1 B to
               64 KiB, with a local counter whose action overwrites the
               source at once; the owner's action finds round r's bytes,
               never the overwrite; the next put waits for the local
    regcache   an origin of the last process puts from a source twice (one
               registration: one allocationBase call), frees it and puts
               from a new allocation (registered again), then, with
               +region_device_reg_cache 2, from three live sources and the
               first again (evicted: registered again); the owner checks
               the bytes of every put
    flush      one origin: a put without a counter (one flush, in the
               owner's CmiRegionLandedUncounted that counts it), a put into
               a counter with no action (one flush, in the owner's
               CmiCounterValue that reads it complete), one into a counter
               with an action (one flush before the action), and one into a
               counter whose round does not complete (one flush, in the
               owner's CmiCounterLanded that counts it); none in a second
               call of each; each flush for a network origin only
    move       one origin puts twice into a counter with N = 4; the owner
               destroys the region and moves the counter: the move
               flushes the network writes, and the region's destroy
               flushes again before its done callback
    stream_after  one origin, under the mock only: a copy queued on the
               stream after a get reads the get's data within the process
               and through IPC, and the old dst through the network; an
               overwrite of src queued after a put (forbidden before local's
               decrement) reaches the owner only through the network
    noreg      one origin: device memory that the network cannot register
               (allocationId fails, the range runs past the allocation) is
               refused through the network, nothing in flight, and goes
               ahead on the other paths; host memory with a stream goes
               ahead
    staging_pool  two origins of one process take turns, each round three
               pieces put from one handler: 24 MiB, 24 MiB, 12 MiB, 12 MiB,
               24 MiB, 12 MiB. Staged, each process's PEs share one pool
               with at most 64 MiB of unused buffers: round 0 allocates
               three pinned buffers and frees one, round 1 (the other PE)
               reuses the two kept, round 2 frees them to keep its three,
               round 3 (the other PE) reuses those, and round 5 (the other
               PE) frees two buffers that round 4's PE allocated
    owner_hold  staged only: the owner holds its copies' completions; a
               reader's local does not fire, and an origin's puts, one into
               a counter and three without, do not land and keep the
               region's destroy waiting, until they are released
    move_early  staged only, ends in CmiAbort: a counter moved before a put
               into it has landed lets the region's destroy complete; the
               owner's copy's completion aborts
    freed_in_flight  two processes through the network, ends in CmiAbort:
               one origin frees a device source while its put is in flight
               and puts from an allocation over the same address
    refused_rdma  ends in CmiAbort: PE 0 gives device memory whose
               registration the network refuses to CmiSetRdmaBufferInfo (a
               zero-copy buffer, which has no path through host memory)
    refused_real  as refused_rdma, without the test hook: a page mapped
               with no access, which ibv refuses; prints "refused_real
               skipped" where the network registers it (tcp)
  +region_test_refuse_device_reg N (error-checking builds): the network
  refuses to register device memory in process N, or in every process for
  -1. Refused in process 0, the owner's device regions publish no remote
  key and the other processes stage; refused only in the others, their
  device sources and get destinations stage (expect=staged in both, or, for
  one process N > 0 of several, staged for N and the expectation for the
  rest); the region of a refused owner is not flushed at its destroy.
  device=N: every PE uses device N (native, for the cluster runs).
  no_flush: the forwarding table has no flushRemoteWrites (no flush).
  shared_src (mixed): the PEs of a process put from one device allocation,
  each from its own piece.
  region_dev=other (mixed): the regions are on the device that is not
  current on the owner's PE (with two devices).
  show_dev: prints the current device at IPC opens and closes, at pinned
  frees by a PE other than the allocating one, at runtimeStream calls and
  staged copies for a device that is not current, and at flushes; and a
  summary of their counts, over the processes, after the PASS line.
 ****************************************************************/

#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <vector>

#ifndef _WIN32
#include <sys/mman.h>
#endif

#include "converse.h"
#include "conv-rdma.h"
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

#if RDM_KERNEL
// check_kernel.cu: every 64-bit word of p set to v on stream; and the
// words of p that are not v, counted by a kernel on stream (waited for),
// with the first one's index and value; -1 on a device error.
extern "C" int rdmFill(void *p, size_t words, unsigned long long v,
                       void *stream);
extern "C" long long rdmCheck(const void *p, size_t words, unsigned long long v,
                              void *stream, unsigned long long *first,
                              unsigned long long *seen);
#endif

static const char *g_mode = "";
static bool g_native = false;
static int g_rounds = -1;
static bool g_hostRegion = false;
static bool g_openFail = false, g_noExport = false, g_hideDevice = false;
static bool g_noIpcOps = false, g_pastAlloc = false, g_noRegOps = false;
static int g_openFailNode = -1; // open_fail=N: only process N's opens fail
static bool g_nordma = false, g_ipcOff = false, g_noFlush = false;
static bool g_sharedSrc = false; // shared_src
// +region_test_refuse_device_reg: -2 none, -1 every process, else one
static int g_refuseNode = -2;
// the owner's (process 0's) device registrations are refused
static bool ownerRefused() { return g_refuseNode == -1 || g_refuseNode == 0; }
// only process node's device registrations are refused, not the owner's:
// its origins stage while the others take the network
// (+region_test_refuse_lci_device D: only on LCI device D; the regions'
// owner, PE 0, exports device 0, which origins post on)
static int g_refuseLciDevice = -1;
static bool originRefused(int node) {
  return g_refuseNode > 0 && g_refuseNode == node && g_refuseLciDevice <= 0;
}
static int g_regCacheMax = 1024;
static int g_forceDevice = -1;
static size_t g_seqBytes = 1 << 20;
static bool g_showDev = false, g_regionOtherDev = false;
static thread_local int t_dev = 0; // this PE's device (myDev)

// The device current on this PE: the runtime's answer (native), else the
// test's choice for the PE (the mock has no current device to read).
static int curDev() {
#if CMK_CUDA
  if (g_native) {
    int d = -1;
    if (cudaGetDevice(&d) != cudaSuccess) return -1;
    return d;
  }
#elif CMK_HIP
  if (g_native) {
    int d = -1;
    if (hipGetDevice(&d) != hipSuccess) return -1;
    return d;
  }
#endif
  return t_dev;
}
static void fail(const char *fmt, ...);
// show_dev: a line per event, at most `limit` per counter and process.
static void showDev(std::atomic<int> &shown, int limit, const char *fmt, ...) {
  if (!g_showDev || shown++ >= limit) return;
  char s[512];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(s, sizeof(s), fmt, ap);
  va_end(ap);
  CmiPrintf("region_device_mixed show_dev: process %d PE %d: %s\n",
            CmiMyNode(), CmiMyPe(), s);
}
// counts of this process, summed at the end (show_dev's summary)
static std::atomic<int> g_crossFrees{0}, g_otherDevCopies{0},
    g_otherDevStreams{0}, g_otherDevCloses{0};
static std::atomic<int> g_shownOpen{0}, g_shownClose{0}, g_shownFree{0},
    g_shownStream{0}, g_shownCopy{0}, g_shownFlush{0};
enum Expect { EXPECT_DEFAULT, EXPECT_IPC, EXPECT_NETWORK, EXPECT_FALLBACK,
              EXPECT_MIXED_PATHS, EXPECT_ANY, EXPECT_STAGED };
static Expect g_expect = EXPECT_DEFAULT;
// The path an origin's device puts and gets take.
// PATH_NET: a put with signal or an RDMA get; PATH_STAGED: through host
// memory, with the put and get messages
enum Path { PATH_NONE, PATH_LOCAL, PATH_IPC, PATH_NET, PATH_STAGED };
static const char *pathName(int p) {
  static const char *n[] = {"the fallback", "within the process", "IPC",
                            "the network", "staging through host memory"};
  return n[p];
}
static const size_t kPiece = 65536;
static const size_t kSizes[] = {1, 7, 64, 1000, 4096, 65536};
static const int kNumSizes = 6;

static int rounds(int dflt) { return g_rounds > 0 ? g_rounds : dflt; }

// ------------------------------------------------ the forwarding table
static const CmiDeviceOps *g_base = nullptr;
static CmiDeviceOps g_ops;
static std::atomic<int> g_opens{0};
static std::atomic<int> g_flushes{0}, g_flushDev{-1}, g_allocBases{0};
struct Held {
  void *stream;
  int dev;
  void (*fn)(void *);
  void *arg;
};
static thread_local bool t_hold = false;
static thread_local std::vector<Held> t_held;

static bool openFailsHere() {
  return g_openFail && (g_openFailNode < 0 || g_openFailNode == CmiMyNode());
}
// the device current at each open, by mapping (show_dev)
static std::mutex g_openDevLock;
static std::map<void *, int> g_openDev;
static void *wIpcOpen(const void *h) {
  g_opens++;
  if (openFailsHere()) return nullptr;
  int cur = curDev();
  void *p = g_base->ipcOpen(h);
  if (p != nullptr) {
    {
      std::lock_guard<std::mutex> g(g_openDevLock);
      g_openDev[p] = cur;
    }
    showDev(g_shownOpen, 8, "IPC open of mapping %p with device %d current", p,
            cur);
  }
  return p;
}
static void wIpcClose(void *p) {
  int opened = -1, cur = curDev();
  {
    std::lock_guard<std::mutex> g(g_openDevLock);
    auto it = g_openDev.find(p);
    if (it != g_openDev.end()) {
      opened = it->second;
      g_openDev.erase(it);
    }
  }
  if (opened >= 0 && opened != cur) g_otherDevCloses++;
  g_base->ipcClose(p);
  int after = curDev();
  showDev(g_shownClose, 8,
          "IPC close of mapping %p (opened with device %d current) with "
          "device %d current; device %d current after the close",
          p, opened, cur, after);
  if (after != cur)
    fail("the IPC close left device %d current, not %d", after, cur);
}
static void wFlush(int dev) {
  g_flushes++;
  g_flushDev = dev;
  showDev(g_shownFlush, 8, "flushRemoteWrites(%d) with device %d current", dev,
          curDev());
  g_base->flushRemoteWrites(dev);
}
// past_alloc: the owner's allocation ends one byte before the region does,
// as for a region over two adjacent allocations. t_shrink does the same on
// this PE, and t_idFail makes allocationId fail (noreg).
static thread_local bool t_shrink = false, t_idFail = false;
static int wAllocationBase(const void *p, uintptr_t *base, size_t *bytes) {
  g_allocBases++;
  int rc = g_base->allocationBase(p, base, bytes);
  if (rc == 0 && ((g_pastAlloc && CmiMyNode() == 0) || t_shrink)) *bytes -= 1;
  return rc;
}
static int wAllocationId(const void *p, uint64_t *id) {
  return t_idFail ? -1 : g_base->allocationId(p, id);
}
static int wIpcGetHandle(void *h, const void *base) {
  return g_noExport ? -1 : g_base->ipcGetHandle(h, base);
}
static uint64_t wDeviceKey(int dev) {
  uint64_t k = g_base->deviceKey(dev);
  return g_hideDevice ? k ^ (0x9e3779b97f4a7c15ull * (uint64_t)(CmiMyNode() + 1))
                      : k;
}
// The pinned buffers allocPinned gave this process, and the copies into
// them (out of device memory or a stream's source) and out of them.
static std::mutex g_pinnedLock;
struct PinnedBuf {
  size_t n;
  int pe, dev; // the allocating PE and its current device
};
static std::map<uintptr_t, PinnedBuf> g_pinned;
static std::atomic<int> g_stagedIn{0}, g_stagedOut{0};
static std::atomic<int> g_pinnedAllocs{0}, g_pinnedFrees{0};
static bool isPinned(const void *p) {
  std::lock_guard<std::mutex> g(g_pinnedLock);
  auto it = g_pinned.upper_bound((uintptr_t)p);
  if (it == g_pinned.begin()) return false;
  --it;
  return (uintptr_t)p - it->first < it->second.n;
}
static void *wAllocPinned(size_t n) {
  void *p = g_base->allocPinned(n);
  if (p != nullptr) {
    g_pinnedAllocs++;
    std::lock_guard<std::mutex> g(g_pinnedLock);
    g_pinned[(uintptr_t)p] = PinnedBuf{n, CmiMyPe(), curDev()};
  }
  return p;
}
static void wFreePinned(void *p) {
  g_pinnedFrees++;
  PinnedBuf b{0, -1, -1};
  {
    std::lock_guard<std::mutex> g(g_pinnedLock);
    auto it = g_pinned.find((uintptr_t)p);
    if (it != g_pinned.end()) {
      b = it->second;
      g_pinned.erase(it);
    }
  }
  if (b.pe >= 0 && b.pe != CmiMyPe()) {
    g_crossFrees++;
    showDev(g_shownFree, 8,
            "frees pinned buffer %p (%zu bytes) with device %d current; PE %d "
            "allocated it with device %d current",
            p, b.n, curDev(), b.pe, b.dev);
  }
  g_base->freePinned(p);
}
static void *wRuntimeStream(int dev) {
  int cur = curDev();
  void *s = g_base->runtimeStream(dev);
  if (dev >= 0 && dev != cur) {
    g_otherDevStreams++;
    int after = curDev();
    showDev(g_shownStream, 4,
            "runtimeStream(%d) with device %d current: stream %p; device %d "
            "current after", dev, cur, s, after);
    if (after != cur)
      fail("runtimeStream(%d) left device %d current, not %d", dev, after,
           cur);
  }
  return s;
}
static void fail(const char *fmt, ...);
static int wCopyAsync(void *dst, const void *src, size_t n, void *stream) {
  bool in = n > 0 && isPinned(dst), out = n > 0 && isPinned(src);
  if (in) g_stagedIn++;
  if (out) g_stagedOut++;
  // The runtime's copies through a pinned buffer run on the runtime stream
  // of the device memory's device: out of a buffer (the owner's arrival,
  // the reader's reply) and, in process 0, which owns every region, into
  // one (the owner's copy out of its region; an origin copies on its own
  // stream).
  const void *dev = out ? dst : in && CmiMyNode() == 0 ? src : nullptr;
  int d = dev != nullptr ? g_base->pointerDevice(dev) : -1;
  if (d >= 0 && stream != g_base->runtimeStream(d))
    fail("a copy of %zu bytes through a pinned buffer ran on stream %p, not "
         "on the runtime stream of device %d, which holds its device memory",
         n, stream, d);
  int cur = curDev();
  if (d >= 0 && d != cur) {
    g_otherDevCopies++;
    showDev(g_shownCopy, 6,
            "%s: %zu bytes %s a pinned buffer on the runtime stream %p of "
            "device %d, with device %d current",
            CmiMyNode() == 0 ? "owner" : "reader", n,
            out ? "out of" : "into", stream, d, cur);
  }
  return g_base->copyAsync(dst, src, n, stream);
}
static void wOnComplete(void *st, int dev, void (*fn)(void *), void *arg) {
  // the mock's runtime streams: each completion on its own device
  for (int d = 0; !g_native && d < 2; d++)
    if (st == g_base->runtimeStream(d) && dev != d)
      fail("a completion on device %d's runtime stream was recorded on "
           "device %d", d, dev);
  if (t_hold) t_held.push_back({st, dev, fn, arg});
  else g_base->onComplete(st, dev, fn, arg);
}
// Gives this PE's held completions to the table, and stops holding.
static void releaseHeld() {
  t_hold = false;
  for (const Held &h : t_held) g_base->onComplete(h.stream, h.dev, h.fn, h.arg);
  t_held.clear();
}

// ------------------------------------------------------------ helpers
static void fail(const char *fmt, ...) {
  char s[512];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(s, sizeof(s), fmt, ap);
  va_end(ap);
  CmiAbort("region_device_mixed %s FAIL on PE %d: %s\n", g_mode, CmiMyPe(), s);
}

static std::atomic<long long> g_qdCreated{0}, g_qdProcessed{0};
static void qdHook(int c, int p) {
  g_qdCreated += c;
  g_qdProcessed += p;
}

static int npes() { return CmiNumPes(); }
static int lastPe() { return npes() - 1; }
// The path origins of process node are expected to take to PE 0; -1: any.
static int expectedPath(int node) {
  if (node == 0) return PATH_LOCAL;
  if (originRefused(node)) return PATH_STAGED;
  switch (g_expect) {
  case EXPECT_IPC: return PATH_IPC;
  case EXPECT_NETWORK: return PATH_NET;
  case EXPECT_STAGED: return PATH_STAGED;
  case EXPECT_FALLBACK: return PATH_NONE;
  case EXPECT_MIXED_PATHS: // IPC on the owner's host, unless its opens fail
    return g_openFailNode == node ||
                   !CmiPeOnSamePhysicalNode(CmiNodeFirst(node), 0)
               ? PATH_NET
               : PATH_IPC;
  default: return -1;
  }
}
// The path this origin took, from whether its call went ahead (able); with
// it attached, so that an IPC registration holds its mapping. Staging and
// the network are told apart by the run (the pinned copies, checked at the
// end).
static int myPath(bool able) {
  if (!able) return PATH_NONE;
  if (CmiMyNode() == 0) return PATH_LOCAL;
  if (CmiRegionDeviceIpcMappings() > 0) return PATH_IPC;
  return g_expect == EXPECT_STAGED || originRefused(CmiMyNode()) ? PATH_STAGED
                                                                 : PATH_NET;
}
static void checkPath(bool able) {
  int want = expectedPath(CmiMyNode()), got = myPath(able);
  if (want >= 0 && got != want)
    fail("process %d's origin took %s, expected %s", CmiMyNode(),
         pathName(got), pathName(want));
}
// flushRemoteWrites runs for rounds with a network contribution
static bool flushExpected() { return g_ops.flushRemoteWrites != nullptr; }
// a device region in a run of several processes is registered with the
// network where the network has put with signal (not under +nordma, LCW or
// +lci_no_put_signal, whose entries expect staging): its destroy flushes
// its device
static int regionFlushes() {
  bool putSignal = !g_nordma && (g_expect != EXPECT_STAGED || g_refuseNode > 0);
  return CmiNumNodes() > 1 && putSignal && !ownerRefused() && flushExpected()
             ? 1 : 0;
}
// this process's flushes so far, and the device of the last one
static void checkFlushes(int want, int dev, const char *when) {
  if (g_flushes.load() != want)
    fail("%s: %d flushes, expected %d", when, g_flushes.load(), want);
  if (want > 0 && g_flushDev.load() != dev)
    fail("%s: the flush was of device %d, expected %d", when,
         g_flushDev.load(), dev);
}

// rc of an origin's device put or get to PE 0's region: true if it went
// ahead. Checks it against the expectation, and a fallback's state.
static bool accepted(int rc, const char *what) {
  int want = expectedPath(CmiMyNode());
  if (rc == CMI_REGION_OK) {
    if (want == PATH_NONE)
      fail("%s from process %d returned CMI_REGION_OK; the fallback was "
           "expected", what, CmiMyNode());
    return true;
  }
  if (rc != CMI_REGION_EUNSUPPORTED || (want >= 0 && want != PATH_NONE))
    fail("%s returned %d", what, rc);
  if (CmiRegionDeviceIpcMappings() != 0)
    fail("%s fell back, and the process holds %d IPC mappings", what,
         CmiRegionDeviceIpcMappings());
  return false;
}

static unsigned char pat(int round, int origin, size_t i) {
  return (unsigned char)(round * 131 + origin * 31 + i * 7 + 1);
}

static int g_devices = 2;
static int myDev() {
  return g_forceDevice >= 0 ? g_forceDevice
                            : (CmiMyNode() + CmiMyRank()) % g_devices;
}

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

static void *makeStream(int i) {
#if CMK_CUDA
  if (g_native) {
    cudaStream_t s;
    if (cudaStreamCreateWithFlags(&s, cudaStreamNonBlocking) != cudaSuccess)
      fail("cudaStreamCreate");
    return (void *)s;
  }
#elif CMK_HIP
  if (g_native) {
    hipStream_t s;
    if (hipStreamCreateWithFlags(&s, hipStreamNonBlocking) != hipSuccess)
      fail("hipStreamCreate");
    return (void *)s;
  }
#endif
  return (void *)(uintptr_t)(0x1000 + i);
}

// This PE's stream for puts and gets (NULL on PE 0, except with a host
// region, whose device puts need a stream), and its stream for the test's
// own copies, which no put or get uses.
static thread_local void *t_stream = nullptr, *t_sync = nullptr;
static void *myStream() {
  if ((CmiMyPe() != 0 || g_hostRegion) && t_stream == nullptr)
    t_stream = makeStream(CmiMyPe());
  return t_stream;
}

// A copy between host and device memory outside the batches, waited for on
// this PE's own stream (native), or memcpy (the mock's device memory is
// host memory).
static void devCopy(void *dst, const void *src, size_t n) {
  if (!g_native) {
    memcpy(dst, src, n);
    return;
  }
#if CMK_CUDA || CMK_HIP
  if (t_sync == nullptr) t_sync = makeStream(-1);
#endif
#if CMK_CUDA
  if (cudaMemcpyAsync(dst, src, n, cudaMemcpyDefault, (cudaStream_t)t_sync) !=
          cudaSuccess ||
      cudaStreamSynchronize((cudaStream_t)t_sync) != cudaSuccess)
    fail("cudaMemcpyAsync of %zu bytes", n);
#elif CMK_HIP
  if (hipMemcpyAsync(dst, src, n, hipMemcpyDefault, (hipStream_t)t_sync) !=
          hipSuccess ||
      hipStreamSynchronize((hipStream_t)t_sync) != hipSuccess)
    fail("hipMemcpyAsync of %zu bytes", n);
#endif
}

static void *devAlloc(size_t n) {
  void *p = g_ops.allocDevice(n, t_dev);
  if (p == nullptr) fail("allocDevice(%zu, %d)", n, t_dev);
  return p;
}

// shared_src (mixed): the PEs of a process put from one allocation, each
// from its own piece of it, made by the first of them to ask
static std::mutex g_sharedLock;
static void *g_sharedBase = nullptr;
static void *sharedSrc() {
  std::lock_guard<std::mutex> g(g_sharedLock);
  if (g_sharedBase == nullptr) g_sharedBase = devAlloc(CmiMyNodeSize() * kPiece);
  return (char *)g_sharedBase + CmiMyRank() * kPiece;
}

static void fillDev(void *p, int round, int origin, size_t n) {
  std::vector<unsigned char> h(n);
  for (size_t i = 0; i < n; i++) h[i] = pat(round, origin, i);
  devCopy(p, h.data(), n);
}

static void expectBytes(const void *p, bool device, int round, int origin,
                        size_t n, const char *what) {
  std::vector<unsigned char> h(n);
  if (device) devCopy(h.data(), p, n);
  else memcpy(h.data(), p, n);
  for (size_t i = 0; i < n; i++)
    if (h[i] != pat(round, origin, i))
      fail("%s: byte %zu is %d, expected %d (round %d, origin %d)", what, i,
           h[i], pat(round, origin, i), round, origin);
}

// ----------------------------------------------------------- messages
enum Op { OP_START, OP_PROBED, OP_ROUND, OP_FINISH, OP_DETACHED, OP_GO,
          OP_DONE, OP_RELEASE, OP_CHECKMAP, OP_QD, OP_QDA, OP_MAPQ, OP_MAPA,
          OP_WAIT };
struct Msg {
  char core[CmiMsgHeaderSizeBytes];
  int op, round, from, a, b, c, d, e, f, g;
  long long created, processed;
  CmiTarget t, t2;
};
CpvDeclare(int, msgIdx);
static void (*g_on)(Msg *) = nullptr;

static Msg *newMsg(int op, int round = 0) {
  Msg *m = (Msg *)CmiAlloc(sizeof(Msg));
  memset((char *)m + CmiMsgHeaderSizeBytes, 0, sizeof(Msg) - CmiMsgHeaderSizeBytes);
  m->op = op;
  m->round = round;
  m->from = CmiMyPe();
  CmiSetHandler(m, CpvAccess(msgIdx));
  return m;
}
static void send(int pe, Msg *m) { CmiSyncSendAndFree(pe, sizeof(Msg), m); }
static void sendOp(int pe, int op, int round = 0, int a = 0, int b = 0,
                   int c = 0) {
  Msg *m = newMsg(op, round);
  m->a = a;
  m->b = b;
  m->c = c;
  send(pe, m);
}

// The end: every process's QD counts, summed, must balance.
static const char *g_passWhat = "";
static int g_qdAnswers = 0;
static long long g_sumCreated = 0, g_sumProcessed = 0;
// the pinned copies (in, out) and allocations, of process 0 and of the
// others
static long long g_ownerIn, g_ownerOut, g_othersIn, g_othersOut, g_allocs;
static long long g_sumCross, g_sumOtherCopies, g_sumOtherStreams,
    g_sumOtherCloses;
static long long stagedCopies() {
  return g_ownerIn + g_ownerOut + g_othersIn + g_othersOut;
}
// Staged puts copy into a pinned buffer at the origin and out of one at the
// owner; staged gets into device memory, the reverse (into host memory: no
// copy at the reader). The cases with no put: get.
static void checkStaging() {
  if (g_expect != EXPECT_STAGED && !originRefused(g_refuseNode)) {
    if (stagedCopies() != 0)
      fail("%lld copies through pinned buffers where nothing is staged",
           stagedCopies());
    return;
  }
  if (g_othersIn != g_ownerOut)
    fail("%lld copies into pinned buffers at the origins, %lld out of them "
         "at the owner", g_othersIn, g_ownerOut);
  if (g_ownerIn < g_othersOut)
    fail("%lld copies into pinned buffers at the owner, %lld out of them at "
         "the readers", g_ownerIn, g_othersOut);
  bool puts = strcmp(g_mode, "get") != 0;
  // get: each origin's four gets into device memory are copied in at the
  // reader, its fifth (into host memory) is not; with only the origins'
  // device registrations refused, the fifth goes through the network
  int perOrigin = g_refuseNode > 0 ? 4 : 5;
  if (!puts && g_othersOut * perOrigin != g_ownerIn * 4)
    fail("%lld staged gets, %lld copied into device memory; expected 4 of "
         "every %d", g_ownerIn, g_othersOut, perOrigin);
  if ((puts && g_othersIn == 0) || g_ownerIn + g_ownerOut == 0)
    fail("staging was expected and %lld copies went through pinned buffers",
         stagedCopies());
  // the buffers are reused
  if (strcmp(g_mode, "mixed") == 0 && g_allocs >= stagedCopies())
    fail("%lld pinned allocations for %lld copies", g_allocs, stagedCopies());
}
static void finish(const char *what) {
  g_passWhat = what;
  for (int n = 0; n < CmiNumNodes(); n++) send(CmiNodeFirst(n), newMsg(OP_QD));
}

// Once every origin's detach callback has run, no process holds a mapping:
// every registration's notice was sent, after its mapping was released. A
// PE's own callback cannot check this where another PE of its process may
// still attach (a registration of its own, with its own mapping).
static void (*g_afterMaps)() = nullptr;
static int g_mapAnswers = 0;
static void checkNoMappings(void (*then)()) {
  g_afterMaps = then;
  g_mapAnswers = 0;
  for (int n = 0; n < CmiNumNodes(); n++) send(CmiNodeFirst(n), newMsg(OP_MAPQ));
}

// Runs then() on this PE once cond() holds, checked once per message the
// PE handles: for what lands from another process after the message that
// reported its issue (a contribution through the network is counted where
// it lands, at poll time).
static thread_local bool (*t_waitCond)() = nullptr;
static thread_local void (*t_waitThen)() = nullptr;
static void waitUntil(bool (*cond)(), void (*then)()) {
  if (cond()) {
    then();
    return;
  }
  t_waitCond = cond;
  t_waitThen = then;
  sendOp(CmiMyPe(), OP_WAIT);
}

static void msgHandler(void *v) {
  Msg *m = (Msg *)v;
  if (m->op == OP_WAIT) {
    if (t_waitCond()) {
      void (*then)() = t_waitThen;
      t_waitCond = nullptr;
      then();
    } else {
      sendOp(CmiMyPe(), OP_WAIT);
    }
  } else if (m->op == OP_MAPQ) {
    Msg *r = newMsg(OP_MAPA);
    r->a = CmiRegionDeviceIpcMappings();
    send(m->from, r);
  } else if (m->op == OP_MAPA) {
    if (m->a != 0)
      fail("process %d holds %d IPC mappings after every detach callback",
           CmiNodeOf(m->from), m->a);
    if (++g_mapAnswers == CmiNumNodes()) g_afterMaps();
  } else if (m->op == OP_QD) {
    Msg *r = newMsg(OP_QDA);
    r->created = g_qdCreated.load();
    r->processed = g_qdProcessed.load();
    r->a = g_stagedIn.load();
    r->b = g_stagedOut.load();
    r->c = g_pinnedAllocs.load();
    r->d = g_crossFrees.load();
    r->e = g_otherDevCopies.load();
    r->f = g_otherDevStreams.load();
    r->g = g_otherDevCloses.load();
    send(m->from, r);
  } else if (m->op == OP_QDA) {
    g_sumCreated += m->created;
    g_sumProcessed += m->processed;
    (CmiNodeOf(m->from) == 0 ? g_ownerIn : g_othersIn) += m->a;
    (CmiNodeOf(m->from) == 0 ? g_ownerOut : g_othersOut) += m->b;
    g_allocs += m->c;
    g_sumCross += m->d;
    g_sumOtherCopies += m->e;
    g_sumOtherStreams += m->f;
    g_sumOtherCloses += m->g;
    if (++g_qdAnswers == CmiNumNodes()) {
      if (g_sumCreated != g_sumProcessed)
        fail("QD: created %lld, processed %lld over %d processes",
             g_sumCreated, g_sumProcessed, CmiNumNodes());
      checkStaging();
      CmiPrintf("region_device_mixed %s PASS: %d processes, %d PEs; %s; QD "
                "balanced at %lld\n", g_mode, CmiNumNodes(), CmiNumPes(),
                g_passWhat, g_sumCreated);
      if (g_showDev)
        CmiPrintf("region_device_mixed show_dev summary: pinned frees by a "
                  "PE other than the allocating one %lld; staged copies on "
                  "the runtime stream of a device not current %lld; "
                  "runtimeStream calls for a device not current %lld; IPC "
                  "closes with a device current other than the open's %lld\n",
                  g_sumCross, g_sumOtherCopies, g_sumOtherStreams,
                  g_sumOtherCloses);
      CmiExit(0);
    }
  } else {
    g_on(m);
  }
  CmiFree(m);
}

// One origin's state on its PE.
struct Origin {
  CmiAttachment att = nullptr, att2 = nullptr, probe = nullptr;
  void *src = nullptr, *dst = nullptr;
  CmiCounter local = nullptr;
  int localFired = 0, round = 0;
  int goAt = 0; // OP_GO to this PE when localFired reaches it
  bool able = false;
  int path = PATH_NONE;
};
static thread_local Origin t_o;

static void onLocal(void *, CmiCounter) {
  t_o.localFired++;
  if (t_o.goAt > 0 && t_o.localFired >= t_o.goAt) {
    t_o.goAt = 0;
    sendOp(CmiMyPe(), OP_GO);
  }
}
// OP_GO to this PE once the local counter has fired `fired` times; at once
// if it has, or if the origin has no path
static void goWhenFired(int fired) {
  if (!t_o.able || t_o.localFired >= fired) sendOp(CmiMyPe(), OP_GO);
  else t_o.goAt = fired;
}
static CmiCounter localCounter() {
  if (t_o.local == nullptr)
    t_o.local = CmiCounterCreate(1, CmiCounterActionFn(onLocal, nullptr),
                                 CMI_COUNTER_AUTO_REARM);
  return t_o.local;
}

// An origin that has no path checks the fallback once: a put and a get
// return CMI_REGION_EUNSUPPORTED, and nothing is in flight.
static void checkFallback(CmiAttachment a) {
  static char host[64];
  if (t_o.src == nullptr) t_o.src = devAlloc(kPiece);
  if (t_o.dst == nullptr) t_o.dst = devAlloc(kPiece);
  if (accepted(CmiPut(a, 0, t_o.src, 64, nullptr, nullptr, myStream()),
               "a device put"))
    fail("a device put went ahead where a get fell back");
  if (accepted(CmiGet(t_o.dst, 64, nullptr, a, 0, nullptr, myStream()),
               "a device get"))
    fail("a device get went ahead where a put fell back");
  if (accepted(CmiPut(a, 0, host, 64, nullptr, nullptr, myStream()),
               "a put from host memory with a stream"))
    fail("a host put went ahead where a device put fell back");
  if (CmiAttachmentInFlight(a) != 0) fail("a refused call is in flight");
}

// ------------------------------------------------------------- mixed
namespace mixed {
// Probe: every PE attaches to its piece (no counter) and to the second
// region, and tries a 0-byte get; the owner then makes the counter of the
// PEs that have a path, and each round sends them their target.
CmiRegion r, r2;
void *mem;
CmiCounter c;
int n, rr, probed, dones;
std::vector<char> able;
bool anyNet; // an origin with a path takes the network
size_t size(int k) { return kSizes[k % kNumSizes]; }
// region_dev=other: the device not current on the owner's PE
int regionDev() { return g_regionOtherDev ? (t_dev + 1) % g_devices : t_dev; }
void sendRound() {
  for (int pe = 0; pe < npes(); pe++) {
    if (!able[pe]) continue;
    Msg *m = newMsg(OP_ROUND, rr);
    if (rr == 0) m->t = CmiTargetMake(r, pe, c);
    send(pe, m);
  }
}
void destroyed(void *) {
  if (++dones == 3) finish("every origin with a path put every round");
}
void onRound(void *, CmiCounter) {
  size_t bytes = size(rr);
  for (int pe = 0; pe < npes(); pe++)
    if (able[pe])
      expectBytes((char *)mem + pe * kPiece, !g_hostRegion, rr, pe, bytes,
                  "the owner's piece");
  checkFlushes(anyNet && flushExpected() ? rr + 1 : 0, regionDev(),
               "a round's firing");
  if (++rr < rounds(30)) {
    CmiCounterRearm(c, n);
    sendRound();
  } else {
    for (int pe = 0; pe < npes(); pe++) sendOp(pe, OP_FINISH);
  }
}
int detachedReports;
// expected IPC opens by process node: one per device region it reaches,
// tried where its opens fail too; -1: not known
int expectedOpens(int node) {
  int regions = 2;
  if (g_expect == EXPECT_ANY) return -1;
  if (expectedPath(node) == PATH_IPC) return regions;
  bool tries = CmiIpcEnabled() && !g_ipcOff && !g_noIpcOps && !g_hideDevice &&
               !g_noExport && !g_pastAlloc;
  if (tries && g_openFail && (g_openFailNode < 0 || g_openFailNode == node))
    return regions;
  return 0;
}
void detachedCb(void *) {
  // the notices of both registrations have been applied: their mappings
  // were closed before the notices were sent
  sendOp(0, OP_DETACHED, 0, t_o.localFired, CmiRegionDeviceIpcMappings(),
         g_opens.load());
}
void on(Msg *m) {
  switch (m->op) {
  case OP_START: { // origin
    t_o.probe = CmiAttachTarget(&m->t);
    t_o.att2 = CmiAttachTarget(&m->t2);
    if (t_o.src == nullptr && g_sharedSrc) t_o.src = sharedSrc();
    if (t_o.src == nullptr) t_o.src = devAlloc(kPiece);
    if (t_o.dst == nullptr) t_o.dst = devAlloc(kPiece);
    t_o.able = accepted(CmiGet(t_o.dst, 0, nullptr, t_o.probe, 0, nullptr,
                               myStream()), "a 0-byte device get");
    // to another process a message, which lands with no copy
    if (t_o.able && CmiPut(t_o.probe, 0, t_o.src, 0, nullptr, nullptr,
                           myStream()) != CMI_REGION_OK)
      fail("a 0-byte device put");
    if (!t_o.able) checkFallback(t_o.probe);
    checkPath(t_o.able);
    sendOp(0, OP_PROBED, 0, t_o.able, CmiRegionDeviceIpcMappings(),
           myPath(t_o.able));
    break;
  }
  case OP_PROBED: { // owner
    able[m->from] = (char)m->a;
    if (m->c == PATH_NET) anyNet = true;
    if (CmiNodeOf(m->from) != 0 && m->c == PATH_IPC && m->b != 2)
      fail("process %d holds %d IPC mappings after its attach, expected 2",
           CmiNodeOf(m->from), m->b);
    if (++probed < npes()) break;
    n = 0;
    for (char a : able) n += a;
    c = CmiCounterCreate(n, CmiCounterActionFn(onRound, nullptr), 0);
    rr = 0;
    sendRound();
    break;
  }
  case OP_ROUND: { // origin
    if (m->round == 0) t_o.att = CmiAttachTarget(&m->t);
    size_t bytes = size(m->round);
    fillDev(t_o.src, m->round, CmiMyPe(), bytes);
    if (!accepted(CmiPut(t_o.att, 0, t_o.src, bytes, nullptr, localCounter(),
                         myStream()), "a device put"))
      fail("a put fell back after the probe's get went ahead");
    t_o.round = m->round + 1;
    break;
  }
  case OP_FINISH: // origin
    // the last round can fire before this PE's local counter does: each
    // is a message, and +randomized_msgq may run them in either order
    goWhenFired(rounds(30));
    break;
  case OP_GO: { // origin, once the local counter has seen every put
    if (t_o.able && t_o.localFired != rounds(30))
      fail("the local counter fired %d times for %d puts", t_o.localFired,
           rounds(30));
    std::vector<CmiAttachment> v{t_o.probe, t_o.att2};
    if (t_o.att != nullptr) {
      if (CmiAttachmentInFlight(t_o.att) != 0)
        fail("a put is in flight after its local counter fired");
      v.push_back(t_o.att);
    }
    CmiDetachTargets(v.data(), (int)v.size(), detachedCb, nullptr);
    break;
  }
  case OP_DETACHED: { // owner
    if (able[m->from] && m->a != rounds(30))
      fail("PE %d's local counter fired %d times", m->from, m->a);
    if (m->b != 0)
      fail("PE %d's process holds %d IPC mappings after its detach callback",
           m->from, m->b);
    int e = expectedOpens(CmiNodeOf(m->from));
    if (CmiNodeOf(m->from) != 0 && e >= 0 && m->c != e)
      fail("process %d made %d IPC open attempts, expected %d",
           CmiNodeOf(m->from), m->c, e);
    if (++detachedReports < npes()) break;
    CmiRegionDestroy(r, 0, destroyed, nullptr);
    CmiRegionDestroy(r2, 0, destroyed, nullptr);
    CmiCounterDestroy(c, 0, destroyed, nullptr);
    break;
  }
  }
}
void start() {
  able.assign(npes(), 0);
  mem = CmiRegionAlloc(kPiece * npes(), g_hostRegion ? CMI_MEM_HOST : CMI_MEM_DEVICE,
                       g_hostRegion ? 0 : regionDev(), 0, &r);
  for (int pe = 0; pe < npes(); pe++)
    if (CmiRegionAddPiece(r, pe * kPiece, kPiece, nullptr, 0) != pe)
      fail("CmiRegionAddPiece");
  CmiRegionAlloc(4096, CMI_MEM_DEVICE, regionDev(), 0, &r2);
  if (g_regionOtherDev)
    CmiPrintf("region_device_mixed mixed: the regions are on device %d, the "
              "owner's PE has device %d current\n", regionDev(), curDev());
  for (int pe = 0; pe < npes(); pe++) {
    Msg *m = newMsg(OP_START);
    m->t = CmiTargetMake(r, pe, nullptr);
    m->t2 = CmiTargetMake(r2, CMI_PIECE_ALL, nullptr);
    send(pe, m);
  }
}
void startHost() {
  // from a host peer, a host region with a stream is refused
  if (CmiNumNodes() > 1) fail("region=host runs in one process");
  g_hostRegion = true;
  start();
}
} // namespace mixed

// ---------------------------------------------------------------- get
namespace getm {
// The owner's region holds pattern (0, piece) in every piece; each origin
// reads the next PE's piece at four sizes and offsets into device memory,
// the fourth into the device that is not current on its PE (with two), and
// a fifth range into host memory.
CmiRegion r;
int reports, dones;
// {bytes, offset}; the last into host memory
const size_t kGets[5][2] = {{1, 0}, {100, 3}, {4096, 4096}, {32768, 32768},
                            {4096, 8192}};
std::vector<unsigned char> t_host[64]; // by PE
void *t_dev2[64];                      // by PE
void destroyed(void *) {
  finish("every origin with a path read five ranges of another PE's piece");
}
void detachedCb(void *) { sendOp(0, OP_DETACHED); }
void destroy() { CmiRegionDestroy(r, 0, destroyed, nullptr); }
void on(Msg *m) {
  switch (m->op) {
  case OP_START: {
    t_o.att = CmiAttachTarget(&m->t);
    t_o.dst = devAlloc(kPiece);
    // the fourth range into the other device (with two): not current here
    t_dev2[CmiMyPe()] = g_ops.allocDevice(kGets[3][0], (t_dev + 1) % g_devices);
    if (t_dev2[CmiMyPe()] == nullptr) fail("allocDevice on the other device");
    int piece = (CmiMyPe() + 1) % npes();
    t_o.able = true;
    std::vector<unsigned char> &host = t_host[CmiMyPe()];
    host.assign(kGets[4][0], 0);
    for (int i = 0; i < 5 && t_o.able; i++) {
      char *dst = i == 3  ? (char *)t_dev2[CmiMyPe()]
                  : i < 4 ? (char *)t_o.dst + kGets[i][1]
                          : (char *)host.data();
      t_o.able = accepted(CmiGet(dst, kGets[i][0], nullptr, t_o.att,
                                 piece * kPiece + kGets[i][1], localCounter(),
                                 myStream()),
                          i < 4 ? "a device get" : "a get into host memory");
    }
    if (!t_o.able) checkFallback(t_o.att);
    checkPath(t_o.able);
    t_o.path = myPath(t_o.able);
    goWhenFired(5); // checks once the five gets have completed
    break;
  }
  case OP_GO: {
    int piece = (CmiMyPe() + 1) % npes();
    // the local counter's firings flushed the gets' device (the network
    // wrote it); its PEs may share firings, so at least one
    if (t_o.path == PATH_NET && flushExpected()) {
      if (g_flushes.load() == 0) fail("no flush after network gets");
    } else if (CmiMyNode() != 0 && g_flushes.load() != 0) {
      fail("%d flushes in a process with no network get", g_flushes.load());
    }
    if (t_o.able) {
      std::vector<unsigned char> h(kPiece);
      devCopy(h.data(), t_o.dst, kPiece);
      devCopy(h.data() + kGets[3][1], t_dev2[CmiMyPe()], kGets[3][0]);
      for (int i = 0; i < 4; i++)
        for (size_t j = 0; j < kGets[i][0]; j++) {
          size_t at = kGets[i][1] + j;
          if (h[at] != pat(0, piece, at))
            fail("get %d: byte %zu is %d, expected %d", i, at, h[at],
                 pat(0, piece, at));
        }
      const std::vector<unsigned char> &host = t_host[CmiMyPe()];
      for (size_t j = 0; j < kGets[4][0]; j++)
        if (host[j] != pat(0, piece, kGets[4][1] + j))
          fail("the get into host memory: byte %zu is %d, expected %d", j,
               host[j], pat(0, piece, kGets[4][1] + j));
    }
    CmiDetachTarget(t_o.att, detachedCb, nullptr);
    break;
  }
  case OP_DETACHED:
    if (++reports == npes()) checkNoMappings(destroy);
    break;
  }
}
void start() {
  void *mem = CmiRegionAlloc(kPiece * npes(), CMI_MEM_DEVICE, t_dev, 0, &r);
  for (int pe = 0; pe < npes(); pe++) {
    CmiRegionAddPiece(r, pe * kPiece, kPiece, nullptr, 0);
    std::vector<unsigned char> h(kPiece);
    for (size_t i = 0; i < kPiece; i++) h[i] = pat(0, pe, i);
    devCopy((char *)mem + pe * kPiece, h.data(), kPiece);
  }
  for (int pe = 0; pe < npes(); pe++) {
    Msg *m = newMsg(OP_START);
    m->t = CmiTargetMake(r, CMI_PIECE_ALL, nullptr);
    send(pe, m);
  }
}
} // namespace getm

// ------------------------------------------------------------ nocounter
namespace nocount {
CmiRegion r;
void *mem;
int reports;
long long peerPuts; // puts the other processes' origins made
int landedFlushes;  // the flushes of the owner's landed counts
bool netPuts;       // an origin put through the network
std::vector<char> able;
void destroyed(void *) {
  // puts without a counter are flushed by the destroy, before done runs
  checkFlushes(landedFlushes + regionFlushes(), t_dev, "the region's destroy");
  for (int pe = 0; pe < npes(); pe++)
    if (able[pe])
      expectBytes((char *)mem + pe * kPiece, true, rounds(20) - 1, pe, kPiece,
                  "a piece after the destroy");
  g_ops.freeDevice(mem);
  finish("the destroy waited for every put without a counter");
}
void detachedCb(void *) {
  sendOp(0, OP_DETACHED, 0, t_o.able ? t_o.localFired : 0, t_o.path);
}
void destroy() { CmiRegionDestroy(r, 0, destroyed, nullptr); }
void putNext() {
  fillDev(t_o.src, t_o.round, CmiMyPe(), kPiece);
  t_o.able = accepted(CmiPut(t_o.att, CmiMyPe() * kPiece, t_o.src, kPiece,
                             nullptr, localCounter(), myStream()),
                      "a device put without a counter");
  if (!t_o.able) checkFallback(t_o.att);
  if (t_o.round == 0) {
    checkPath(t_o.able);
    t_o.path = myPath(t_o.able);
  }
  t_o.round++;
}
void on(Msg *m) {
  switch (m->op) {
  case OP_START:
    t_o.att = CmiAttachTarget(&m->t);
    t_o.src = devAlloc(kPiece);
    putNext();
    goWhenFired(t_o.round);
    break;
  case OP_GO:
    // the next put once the previous one's local counter has fired: its
    // source is free, and it has landed
    if (t_o.able && t_o.round < rounds(20)) {
      putNext();
      goWhenFired(t_o.round);
    } else {
      CmiDetachTarget(t_o.att, detachedCb, nullptr);
    }
    break;
  case OP_DETACHED:
    if (CmiNodeOf(m->from) != 0) peerPuts += m->a;
    able[m->from] = m->a > 0;
    if (m->a > 0 && m->b == PATH_NET) netPuts = true;
    if (++reports < npes()) break;
    waitUntil([] { return (long long)CmiRegionLandedUncounted(r) >= peerPuts; },
              [] {
                if ((long long)CmiRegionLandedUncounted(r) != peerPuts)
                  fail("the region's landed count is %llu, the other "
                       "processes put %lld",
                       (unsigned long long)CmiRegionLandedUncounted(r),
                       peerPuts);
                // the landed counts flushed the network's puts: at least
                // once where the other processes put through the network
                landedFlushes = g_flushes.load();
                if (netPuts && flushExpected() ? landedFlushes == 0
                                               : landedFlushes != 0)
                  fail("%d flushes at the landed counts of %lld puts without "
                       "a counter (through the network: %s)", landedFlushes,
                       peerPuts, netPuts ? "yes" : "no");
                checkNoMappings(destroy);
              });
    break;
  }
}
void start() {
  able.assign(npes(), 0);
  mem = devAlloc(kPiece * npes());
  r = CmiRegionCreate(mem, kPiece * npes(), CMI_MEM_DEVICE, t_dev, 0);
  for (int pe = 0; pe < npes(); pe++) {
    Msg *m = newMsg(OP_START);
    m->t = CmiTargetMake(r, CMI_PIECE_ALL, nullptr);
    send(pe, m);
  }
}
} // namespace nocount

// ---------------------------------------------------------- two_regions
namespace two {
CmiRegion ra, rb;
void *mem;
int dones;
int mapped() { return expectedPath(CmiMyNode()) == PATH_IPC ? 1 : 0; }
void destroyed(void *) {
  if (++dones < 2) return;
  if (t_o.able) {
    expectBytes(mem, true, 1, 0, kPiece, "region A");
    expectBytes((char *)mem + kPiece, true, 2, 0, kPiece, "region B");
  }
  g_ops.freeDevice(mem);
  finish("two regions of one allocation share one mapping");
}
void secondDone(void *) {
  if (CmiRegionDeviceIpcMappings() != 0)
    fail("%d IPC mappings after both detaches", CmiRegionDeviceIpcMappings());
  sendOp(0, OP_DETACHED, 0, t_o.able);
}
void firstDone(void *) {
  if (CmiRegionDeviceIpcMappings() != mapped())
    fail("%d IPC mappings after the first detach, expected %d",
         CmiRegionDeviceIpcMappings(), mapped());
  CmiDetachTarget(t_o.att2, secondDone, nullptr);
}
void on(Msg *m) {
  switch (m->op) {
  case OP_START:
    t_o.att = CmiAttachTarget(&m->t);
    t_o.att2 = CmiAttachTarget(&m->t2);
    if (CmiRegionDeviceIpcMappings() != mapped())
      fail("%d IPC mappings after attaching to both, expected %d",
           CmiRegionDeviceIpcMappings(), mapped());
    t_o.src = devAlloc(2 * kPiece);
    fillDev(t_o.src, 1, 0, kPiece);
    fillDev((char *)t_o.src + kPiece, 2, 0, kPiece);
    t_o.able = accepted(CmiPut(t_o.att, 0, t_o.src, kPiece, nullptr,
                               localCounter(), myStream()), "a put into A");
    if (t_o.able) {
      if (!accepted(CmiPut(t_o.att2, 0, (char *)t_o.src + kPiece, kPiece,
                           nullptr, localCounter(), myStream()), "a put into B"))
        fail("a put into B fell back where one into A went ahead");
    } else {
      checkFallback(t_o.att2);
    }
    goWhenFired(2);
    break;
  case OP_GO:
    CmiDetachTarget(t_o.att, firstDone, nullptr);
    break;
  case OP_DETACHED:
    t_o.able = m->a;
    CmiRegionDestroy(ra, 0, destroyed, nullptr);
    CmiRegionDestroy(rb, 0, destroyed, nullptr);
    break;
  }
}
void start() {
  mem = devAlloc(2 * kPiece);
  ra = CmiRegionCreate(mem, kPiece, CMI_MEM_DEVICE, t_dev, 0);
  rb = CmiRegionCreate((char *)mem + kPiece, kPiece, CMI_MEM_DEVICE, t_dev, 0);
  Msg *m = newMsg(OP_START);
  m->t = CmiTargetMake(ra, CMI_PIECE_ALL, nullptr);
  m->t2 = CmiTargetMake(rb, CMI_PIECE_ALL, nullptr);
  if (memcmp(m->t.devHandle, m->t2.devHandle, sizeof(m->t.devHandle)) != 0)
    fail("the targets of two regions of one allocation carry different "
         "IPC handles");
  send(lastPe(), m);
}
} // namespace two

// ------------------------------------------------------------- refcount
namespace refc {
CmiRegion r;
void *mem;
int cycle, sameAddress;
std::vector<void *> seen;
bool peer() { return CmiNodeOf(lastPe()) != 0; }
void next();
void destroyed(void *) {
  if (++cycle < rounds(20)) {
    next();
    return;
  }
  static char what[160];
  snprintf(what, sizeof(what), "%d attach, put and detach cycles, %d regions "
           "at an earlier region's address", cycle, sameAddress);
  finish(what);
}
void detachedCb(void *) {
  sendOp(0, OP_DONE, t_o.round, t_o.able, CmiRegionDeviceIpcMappings(),
         g_opens.load());
}
int doneRound, doneAble, doneOpens;
// once the put has landed (through the network: after the notice)
void checkCycle() {
  if (doneAble) {
    expectBytes(mem, true, doneRound, 0, kPiece, "the region");
    if (CmiRegionLandedUncounted(r) != (peer() ? 1u : 0u))
      fail("cycle %d: the region's landed count is %llu", doneRound,
           (unsigned long long)CmiRegionLandedUncounted(r));
    if (expectedPath(CmiNodeOf(lastPe())) == PATH_IPC &&
        doneOpens != doneRound + 1)
      fail("cycle %d: %d IPC opens so far; each cycle opens its own",
           doneRound, doneOpens);
  }
  CmiRegionDestroy(r, 0, destroyed, nullptr);
}
void on(Msg *m) {
  switch (m->op) {
  case OP_GO: { // origin: attach, put, detach in one handler
    CmiAttachment a = CmiAttachTarget(&m->t);
    if (t_o.src == nullptr) t_o.src = devAlloc(kPiece);
    fillDev(t_o.src, m->round, 0, kPiece);
    t_o.able = accepted(CmiPut(a, 0, t_o.src, kPiece, nullptr, nullptr,
                               myStream()), "a device put");
    if (!t_o.able) checkFallback(a);
    if (m->round == 0) checkPath(t_o.able);
    t_o.round = m->round;
    CmiDetachTarget(a, detachedCb, nullptr);
    break;
  }
  case OP_DONE: // owner
    if (m->b != 0)
      fail("cycle %d: the origin's process holds %d IPC mappings after its "
           "detach callback", m->round, m->b);
    doneRound = m->round;
    doneAble = m->a;
    doneOpens = m->c;
    waitUntil([] {
      return !doneAble || CmiRegionLandedUncounted(r) >= (peer() ? 1u : 0u);
    }, checkCycle);
    break;
  }
}
void next() {
  mem = CmiRegionAlloc(kPiece, CMI_MEM_DEVICE, t_dev, 0, &r);
  if (std::find(seen.begin(), seen.end(), mem) != seen.end()) sameAddress++;
  seen.push_back(mem);
  Msg *m = newMsg(OP_GO, cycle);
  m->t = CmiTargetMake(r, CMI_PIECE_ALL, nullptr);
  send(lastPe(), m);
}
void start() { next(); }
} // namespace refc

// ----------------------------------------------------------- detach_all
namespace dall {
// The owner destroys only once it has the origin's registration, which the
// API does not report: the origin attaches to the region and to probe
// counter P in one CmiAttachTargets call (one registration message, applied
// in one handler), and detaches from P with a done callback; the owner then
// destroys P, which completes only once that registration has been applied
// (as region_device_local's detach_inflight does).
CmiRegion r;
CmiCounter P;
void *mem;
bool able, destroyedYet;
int polls;
const int kPuts = 8;
void destroyed(void *) {
  destroyedYet = true;
  if (able) {
    if (polls < 20) fail("the destroy completed while the copies were held");
    for (int i = 0; i < kPuts; i++)
      expectBytes((char *)mem + i * 4096, true, i, 1, 4096,
                  "a piece after the destroy");
  }
  g_ops.freeDevice(mem);
  sendOp(lastPe(), OP_CHECKMAP);
}
void on(Msg *m) {
  switch (m->op) {
  case OP_START: { // origin
    CmiTarget both[2] = {m->t, m->t2};
    CmiAttachment out[2];
    CmiAttachTargets(both, 2, out);
    t_o.att = out[0];
    t_o.src = devAlloc(kPuts * 4096);
    for (int i = 0; i < kPuts; i++)
      fillDev((char *)t_o.src + i * 4096, i, 1, 4096);
    CmiDetachTarget(out[1], [](void *) { sendOp(0, OP_GO); }, nullptr);
    break;
  }
  case OP_GO: // owner: the origin's registration has been applied
    CmiCounterDestroy(P, 0, [](void *) { sendOp(lastPe(), OP_ROUND); },
                      nullptr);
    break;
  case OP_ROUND: // origin: the puts, their completions held
    t_hold = true;
    t_o.able = true;
    for (int i = 0; i < kPuts && t_o.able; i++)
      t_o.able = accepted(CmiPut(t_o.att, i * 4096, (char *)t_o.src + i * 4096,
                                 4096, nullptr, nullptr, myStream()),
                          "a device put");
    if (!t_o.able) checkFallback(t_o.att);
    checkPath(t_o.able);
    sendOp(0, OP_DONE, 0, t_o.able);
    break;
  case OP_DONE: // owner
    able = m->a;
    CmiRegionDestroy(r, CMI_DESTROY_DETACH_ALL, destroyed, nullptr);
    sendOp(0, OP_FINISH);
    break;
  case OP_FINISH: // owner: the destroy waits while the copies are held
    if (able && destroyedYet)
      fail("the destroy completed while the copies were held");
    if (++polls < 20) sendOp(0, OP_FINISH);
    else sendOp(lastPe(), OP_RELEASE);
    break;
  case OP_RELEASE: // origin
    releaseHeld();
    break;
  case OP_CHECKMAP: // origin, once the destroy has completed
    if (CmiRegionDeviceIpcMappings() != 0)
      fail("%d IPC mappings after the owner's destroy",
           CmiRegionDeviceIpcMappings());
    sendOp(0, OP_DETACHED);
    break;
  case OP_DETACHED:
    finish("the destroy with CMI_DESTROY_DETACH_ALL waited for the copies in "
           "flight");
    break;
  }
}
void start() {
  if (CmiNumNodes() < 2) fail("needs two processes");
  mem = devAlloc(kPuts * 4096);
  r = CmiRegionCreate(mem, kPuts * 4096, CMI_MEM_DEVICE, t_dev, 0);
  P = CmiCounterCreate(1, CmiCounterActionNone(), 0);
  Msg *m = newMsg(OP_START);
  m->t = CmiTargetMake(r, CMI_PIECE_ALL, nullptr);
  m->t2 = CmiTargetMake(nullptr, CMI_PIECE_ALL, P);
  send(lastPe(), m);
}
} // namespace dall

// ----------------------------------------------------------- owner_hold
namespace ohold {
// Staged only: the owner (PE 0) holds the completions of its own copies,
// so that what lands at a copy's completion is seen to wait for it. First
// a reader (PE lastPe - 1) gets 64 bytes into device memory: its local has
// not fired once the owner's copy out of the region is issued, and fires
// after the release. Then the origin (last PE) puts 4096 bytes into counter
// c (N = 1) and three of 1024 bytes without a counter, waits for its
// locals and detaches. Once the owner's four copies are issued: c has not
// fired and nothing has landed (CmiCounterLanded, CmiRegionLandedUncounted),
// and the region's destroy, called then, waits through 20 messages to
// itself; after the release, c fires and the destroy completes, with every
// byte in place. A watchdog aborts with the phase's name if a step never
// comes.
CmiRegion r;
CmiCounter c;
void *mem;
int fired, polls, detaches;
bool destroyedYet, done;
const char *phase = "the reader's get";
const size_t kGetAt = 7168; // the 1024 bytes no put writes
int reader() { return lastPe() - 1; }
void watchdog(void *, double) {
  if (!done)
    fail("owner_hold: no progress after 60 s in phase: %s", phase);
}
void onFire(void *, CmiCounter) { fired++; }
void checkHeld(const char *when) {
  if (fired != 0 || CmiCounterValue(c) != 1 || CmiCounterLanded(c) != 0)
    fail("%s: counter c fired (%d), or its value is %d and landed %lld, "
         "while the owner held its copies", when, fired, CmiCounterValue(c),
         (long long)CmiCounterLanded(c));
  if (CmiRegionLandedUncounted(r) != 0)
    fail("%s: %llu puts without a counter landed while the owner held its "
         "copies", when, (unsigned long long)CmiRegionLandedUncounted(r));
  if (destroyedYet) fail("%s: the destroy completed", when);
}
void destroyed(void *) { destroyedYet = true; }
void endCheck() {
  expectBytes(mem, true, 1, 1, 4096, "the counted put");
  for (int i = 0; i < 3; i++)
    expectBytes((char *)mem + 4096 + i * 1024, true, 2 + i, 1, 1024,
                "a put without a counter");
  g_ops.freeDevice(mem);
  phase = "the counter's destroy";
  CmiCounterDestroy(c, 0, [](void *) {
    done = true;
    finish("the owner's held copies kept the counter, the landed count and "
           "the destroy waiting, and a reader's local");
  }, nullptr);
}
void on(Msg *m) {
  switch (m->op) {
  case OP_START: // reader or origin
    t_o.att = CmiAttachTarget(&m->t);
    t_o.able = true;
    if (CmiMyPe() == reader()) {
      t_o.dst = devAlloc(64);
      if (CmiGet(t_o.dst, 64, nullptr, t_o.att, kGetAt, localCounter(),
                 myStream()) != CMI_REGION_OK)
        fail("owner_hold: the get was refused");
      break;
    }
    t_o.att2 = CmiAttachTarget(&m->t2);
    t_o.src = devAlloc(4096 + 3 * 1024);
    fillDev(t_o.src, 1, 1, 4096);
    for (int i = 0; i < 3; i++)
      fillDev((char *)t_o.src + 4096 + i * 1024, 2 + i, 1, 1024);
    if (CmiPut(t_o.att, 0, t_o.src, 4096, nullptr, localCounter(),
               myStream()) != CMI_REGION_OK)
      fail("owner_hold: the counted put was refused");
    for (int i = 0; i < 3; i++)
      if (CmiPut(t_o.att2, 4096 + i * 1024, (char *)t_o.src + 4096 + i * 1024,
                 1024, nullptr, localCounter(), myStream()) != CMI_REGION_OK)
        fail("owner_hold: a put without a counter was refused");
    goWhenFired(4);
    break;
  case OP_ROUND: // reader: has the get's local fired?
    sendOp(0, OP_PROBED, 0, t_o.localFired);
    break;
  case OP_PROBED: // owner
    if (m->a != 0)
      fail("the reader's local fired while the owner held its copy out of "
           "the region");
    phase = "the reader's get after the release";
    releaseHeld();
    sendOp(reader(), OP_FINISH);
    break;
  case OP_FINISH: // reader, or the owner's messages to itself
    if (CmiMyPe() == reader()) {
      goWhenFired(1);
      break;
    }
    checkHeld("the destroy's wait");
    if (++polls < 20) {
      sendOp(0, OP_FINISH);
      break;
    }
    phase = "the puts' landing after the release";
    releaseHeld();
    waitUntil([] { return fired == 1 && destroyedYet; }, endCheck);
    break;
  case OP_GO:
    if (CmiMyPe() == reader()) { // the get's local fired
      expectBytes(t_o.dst, true, 9, 0, 64, "the get");
      CmiDetachTarget(t_o.att, [](void *) { sendOp(0, OP_DETACHED); },
                      nullptr);
      break;
    }
    // origin: the four locals fired
    detaches = 0;
    for (CmiAttachment a : {t_o.att, t_o.att2})
      CmiDetachTarget(a, [](void *) {
        if (++detaches == 2) sendOp(0, OP_DONE);
      }, nullptr);
    break;
  case OP_DETACHED: { // owner: the reader detached; now the puts
    phase = "the origin's puts";
    t_hold = true;
    Msg *o = newMsg(OP_START);
    o->t = CmiTargetMake(r, CMI_PIECE_ALL, c);
    o->t2 = CmiTargetMake(r, CMI_PIECE_ALL, nullptr);
    send(lastPe(), o);
    break;
  }
  case OP_DONE: // owner: the origin detached
    phase = "the owner's copies of the puts";
    waitUntil([] { return g_stagedOut.load() >= 4; }, [] {
      checkHeld("the four copies issued");
      phase = "the destroy's wait";
      CmiRegionDestroy(r, 0, destroyed, nullptr);
      sendOp(0, OP_FINISH);
    });
    break;
  }
}
void start() {
  if (g_expect != EXPECT_STAGED || CmiNumNodes() < 2 || npes() < 4)
    fail("needs staging, two processes and four PEs");
  CcdCallFnAfter(watchdog, nullptr, 60000);
  mem = devAlloc(8192);
  std::vector<unsigned char> h(1024);
  for (size_t i = 0; i < 1024; i++) h[i] = pat(9, 0, i);
  devCopy((char *)mem + kGetAt, h.data(), 1024);
  r = CmiRegionCreate(mem, 8192, CMI_MEM_DEVICE, t_dev, 0);
  c = CmiCounterCreate(1, CmiCounterActionFn(onFire, nullptr), 0);
  t_hold = true;
  Msg *m = newMsg(OP_START);
  m->t = CmiTargetMake(r, CMI_PIECE_ALL, nullptr);
  send(reader(), m);
  phase = "the owner's copy out of the region";
  waitUntil([] { return g_stagedIn.load() >= 1; },
            [] { sendOp(reader(), OP_ROUND); });
}
} // namespace ohold

// ----------------------------------------------------------- move_early
namespace mearly {
// Staged only, ends in CmiAbort: the owner holds its copies' completions;
// the origin (last PE) puts 4096 bytes into counter c (N = 2) and detaches.
// Once the owner's copy is issued, it destroys the region and moves c
// before the put has landed (forbidden: CmiCounterLanded is 0), so the
// destroy completes; the copy's completion, released then, aborts naming
// the move.
CmiRegion r;
CmiCounter c;
void *mem;
void on(Msg *m) {
  switch (m->op) {
  case OP_START: // origin
    t_o.att = CmiAttachTarget(&m->t);
    t_o.able = true;
    t_o.src = devAlloc(4096);
    fillDev(t_o.src, 1, 1, 4096);
    if (CmiPut(t_o.att, 0, t_o.src, 4096, nullptr, localCounter(),
               myStream()) != CMI_REGION_OK)
      fail("move_early: the put was refused");
    goWhenFired(1);
    break;
  case OP_GO: // origin
    CmiDetachTarget(t_o.att, [](void *) { sendOp(0, OP_DONE); }, nullptr);
    break;
  case OP_DONE: // owner
    waitUntil([] { return g_stagedOut.load() >= 1; }, [] {
      CmiRegionDestroy(r, 0, [](void *) {
        CmiPrintf("move_early: the region's destroy completed\n");
      }, nullptr);
      CmiCounterState st;
      CmiCounterMove(c, &st);
      releaseHeld();
    });
    break;
  }
}
void start() {
  if (g_expect != EXPECT_STAGED || CmiNumNodes() < 2)
    fail("needs staging and two processes");
  mem = devAlloc(4096);
  r = CmiRegionCreate(mem, 4096, CMI_MEM_DEVICE, t_dev, 0);
  c = CmiCounterCreate(2, CmiCounterActionNone(), 0);
  t_hold = true;
  Msg *m = newMsg(OP_START);
  m->t = CmiTargetMake(r, CMI_PIECE_ALL, c);
  send(lastPe(), m);
}
} // namespace mearly

// ------------------------------------------------------------------ qd
namespace qd {
CmiRegion r;
CmiCounter c;
int n, reports, dones;
void destroyed(void *) {
  if (++dones == 2) finish("a counter with no action fed by device puts");
}
void detachedCb(void *) { sendOp(0, OP_DETACHED); }
void on(Msg *m) {
  switch (m->op) {
  case OP_START:
    t_o.att = CmiAttachTarget(&m->t);
    t_o.src = devAlloc(4096);
    fillDev(t_o.src, 3, CmiMyPe(), 4096);
    t_o.able = accepted(CmiPut(t_o.att, 0, t_o.src, 4096, nullptr,
                               localCounter(), myStream()), "a device put");
    if (!t_o.able) checkFallback(t_o.att);
    checkPath(t_o.able);
    goWhenFired(1);
    break;
  case OP_GO:
    sendOp(0, OP_DONE, 0, t_o.able);
    break;
  case OP_DONE:
    n += m->a;
    if (++reports < npes()) break;
    // within the process and through IPC, a put's batch decrements its
    // counter before its local counter; through the network the write
    // lands after its local completion may be reported
    waitUntil([] { return CmiCounterValue(c) <= npes() - n; }, [] {
      if (CmiCounterValue(c) != npes() - n)
        fail("the counter is %d after %d puts of %d", CmiCounterValue(c), n,
             npes());
      for (int pe = 0; pe < npes(); pe++) sendOp(pe, OP_FINISH);
      reports = 0;
    });
    break;
  case OP_FINISH:
    CmiDetachTarget(t_o.att, detachedCb, nullptr);
    break;
  case OP_DETACHED:
    if (++reports < npes()) break;
    CmiRegionDestroy(r, 0, destroyed, nullptr);
    CmiCounterDestroy(c, 0, destroyed, nullptr);
    break;
  }
}
void start() {
  CmiRegionAlloc(4096 * npes(), CMI_MEM_DEVICE, t_dev, 0, &r);
  for (int pe = 0; pe < npes(); pe++)
    CmiRegionAddPiece(r, pe * 4096, 4096, nullptr, 0);
  c = CmiCounterCreate(npes(), CmiCounterActionNone(), 0);
  for (int pe = 0; pe < npes(); pe++) {
    Msg *m = newMsg(OP_START);
    m->t = CmiTargetMake(r, pe, c);
    send(pe, m);
  }
}
} // namespace qd

// ------------------------------------------------------------ sequence
namespace seq {
CmiRegion r;
CmiCounter c;
void *mem, *ownerStream;
int rr, dones;
double t0;
std::vector<uint64_t> host, srcHost; // the owner's, the origin's
bool able;
size_t words() { return g_seqBytes / 8; }
bool kernel() {
#if RDM_KERNEL
  return g_native;
#else
  return false;
#endif
}
void destroyed(void *) {
  if (++dones < 2) return;
  static char what[240];
  if (able)
    snprintf(what, sizeof(what), "%d rounds of %zu bytes, every word checked "
             "%s, 0 mismatched (%.1f us per round)", rr, g_seqBytes,
             kernel() ? "by a kernel" : "on the host",
             (CmiWallTimer() - t0) / rr * 1e6);
  else
    snprintf(what, sizeof(what), "the origin's process has no device path");
  finish(what);
}
void detachedCb(void *) { sendOp(0, OP_DETACHED, 0, t_o.able); }
// the origin's source, every word v: a kernel, or a copy from the host
// (the mock's runs at this PE's next poll), on the put's stream: the put
// must wait for it
void fillSource(uint64_t v) {
#if RDM_KERNEL
  if (g_native) {
    if (rdmFill(t_o.src, words(), v, myStream()) != 0) fail("the fill kernel");
    return;
  }
#endif
  for (uint64_t &w : srcHost) w = v;
  if (g_ops.copyAsync(t_o.src, srcHost.data(), g_seqBytes, myStream()) < 0)
    fail("the source's copy");
}
// the words of the owner's region that are not v
size_t countBad(uint64_t v, size_t *first, uint64_t *seen) {
#if RDM_KERNEL
  if (g_native) {
    unsigned long long f = 0, x = 0;
    long long bad = rdmCheck(mem, words(), v, ownerStream, &f, &x);
    if (bad < 0) fail("the check kernel");
    *first = (size_t)f;
    *seen = (uint64_t)x;
    return (size_t)bad;
  }
#endif
  devCopy(host.data(), mem, g_seqBytes);
  size_t bad = 0;
  for (size_t i = 0; i < host.size(); i++)
    if (host[i] != v && bad++ == 0) {
      *first = i;
      *seen = host[i];
    }
  return bad;
}
void onRound(void *, CmiCounter) {
  uint64_t want = (uint64_t)(rr + 1);
  size_t first = 0;
  uint64_t seen = 0;
  size_t bad = countBad(want, &first, &seen);
  if (bad != 0)
    fail("round %d: %zu of %zu words are not %llu (word %zu is %llu)", rr + 1,
         bad, words(), (unsigned long long)want, first,
         (unsigned long long)seen);
  int path = expectedPath(CmiNodeOf(lastPe()));
  if (path >= 0)
    checkFlushes(path == PATH_NET && flushExpected() ? rr + 1 : 0, t_dev,
                 "a round's firing");
  if (++rr < rounds(200)) {
    CmiCounterRearm(c, 1);
    sendOp(lastPe(), OP_ROUND, rr);
  } else {
    sendOp(lastPe(), OP_FINISH);
  }
}
void on(Msg *m) {
  switch (m->op) {
  case OP_START:
    t_o.att = CmiAttachTarget(&m->t);
    t_o.src = devAlloc(g_seqBytes);
    srcHost.assign(words(), 0);
    [[fallthrough]]; // round 0
  case OP_ROUND: {
    fillSource((uint64_t)(m->round + 1));
    t_o.able = accepted(CmiPut(t_o.att, 0, t_o.src, g_seqBytes, nullptr,
                               nullptr, myStream()), "a device put");
    if (m->round == 0) checkPath(t_o.able);
    if (!t_o.able) {
      checkFallback(t_o.att);
      sendOp(0, OP_DONE);
    }
    break;
  }
  case OP_DONE: // the origin has no path; the destroy ends the open round
    able = false;
    sendOp(lastPe(), OP_FINISH);
    break;
  case OP_FINISH:
    CmiDetachTarget(t_o.att, detachedCb, nullptr);
    break;
  case OP_DETACHED:
    CmiRegionDestroy(r, 0, destroyed, nullptr);
    CmiCounterDestroy(c, 0, destroyed, nullptr);
    break;
  }
}
void start() {
  if (g_seqBytes < 8 || g_seqBytes % 8 != 0) fail("bytes= takes a multiple of 8");
  mem = CmiRegionAlloc(g_seqBytes, CMI_MEM_DEVICE, t_dev, 0, &r);
  host.assign(words(), 0);
  devCopy(mem, host.data(), g_seqBytes);
  if (kernel()) ownerStream = makeStream(-2);
  c = CmiCounterCreate(1, CmiCounterActionFn(onRound, nullptr), 0);
  able = true;
  t0 = CmiWallTimer();
  Msg *m = newMsg(OP_START);
  m->t = CmiTargetMake(r, CMI_PIECE_ALL, c);
  send(lastPe(), m);
}
} // namespace seq

// --------------------------------------------------------- local_order
namespace lorder {
// The origin (last PE) puts round r, kSizes[r % 6] bytes, with a local
// counter whose action overwrites the whole source at once; the owner's
// action (N = 1) finds round r's bytes in the piece. The origin's next put
// waits for the previous one's local.
CmiRegion r;
CmiCounter c, local;
void *mem;
int rr, dones, localFired, pending = -1;
std::vector<unsigned char> junk;
size_t size(int k) { return kSizes[k % kNumSizes]; }
void destroyed(void *) {
  if (++dones == 2)
    finish("the owner never saw a source overwritten after its local fired");
}
void put(int round) {
  fillDev(t_o.src, round, 0, size(round));
  t_o.able = accepted(CmiPut(t_o.att, 0, t_o.src, size(round), nullptr, local,
                             myStream()), "a device put");
  if (round == 0) checkPath(t_o.able);
  if (!t_o.able) fail("local_order needs a device path");
}
void onLocal(void *, CmiCounter) {
  devCopy(t_o.src, junk.data(), kPiece);
  if (++localFired == pending) {
    pending = -1;
    put(localFired);
  }
}
void onRound(void *, CmiCounter) {
  expectBytes(mem, true, rr, 0, size(rr), "the piece at the firing");
  if (++rr < rounds(60)) {
    CmiCounterRearm(c, 1);
    sendOp(lastPe(), OP_ROUND, rr);
  } else {
    sendOp(lastPe(), OP_FINISH);
  }
}
void on(Msg *m) {
  switch (m->op) {
  case OP_START:
    t_o.att = CmiAttachTarget(&m->t);
    t_o.src = devAlloc(kPiece);
    junk.assign(kPiece, 0xEE);
    local = CmiCounterCreate(1, CmiCounterActionFn(onLocal, nullptr),
                             CMI_COUNTER_AUTO_REARM);
    put(0);
    break;
  case OP_ROUND:
    if (localFired >= m->round) put(m->round);
    else pending = m->round;
    break;
  case OP_FINISH:
    CmiDetachTarget(t_o.att, [](void *) { sendOp(0, OP_DETACHED); }, nullptr);
    break;
  case OP_DETACHED:
    CmiRegionDestroy(r, 0, destroyed, nullptr);
    CmiCounterDestroy(c, 0, destroyed, nullptr);
    break;
  }
}
void start() {
  mem = CmiRegionAlloc(kPiece, CMI_MEM_DEVICE, t_dev, 0, &r);
  c = CmiCounterCreate(1, CmiCounterActionFn(onRound, nullptr), 0);
  Msg *m = newMsg(OP_START);
  m->t = CmiTargetMake(r, CMI_PIECE_ALL, c);
  send(lastPe(), m);
}
} // namespace lorder

// ------------------------------------------------------------ regcache
namespace regc {
// The origin (last PE) puts 4096 bytes from a series of sources; its
// process's allocationBase calls are the registration cache's misses (doc:
// "The registration cache"). The owner's counter (N = 1) checks the bytes
// of every put, the one from the reallocated source among them, and
// acknowledges it; each put waits for that and for its local counter.
CmiRegion r;
CmiCounter c;
void *mem;
int dones, seen, acks;
bool waiting;
void *A, *A2, *B, *C, *D;
int step, sameAddress;
const int kPuts = 7;
void destroyed(void *) {
  if (++dones < 2) return;
  static char what[160];
  snprintf(what, sizeof(what), "%d puts from 5 sources, each checked, a "
           "reallocation %s the first source's address", kPuts,
           sameAddress ? "at" : "not at");
  finish(what);
}
void onPut(void *, CmiCounter) {
  expectBytes(mem, true, seen, 0, 4096, "a put's bytes");
  int path = expectedPath(CmiNodeOf(lastPe()));
  if (path >= 0)
    checkFlushes(path == PATH_NET && flushExpected() ? seen + 1 : 0, t_dev,
                 "a put's firing");
  sendOp(lastPe(), OP_ROUND, ++seen);
}
void put(void *src, int round) {
  fillDev(src, round, 0, 4096);
  if (!accepted(CmiPut(t_o.att, 0, src, 4096, nullptr, localCounter(),
                       myStream()), "a device put"))
    fail("regcache needs a device path");
  waiting = true;
  goWhenFired(round + 1);
}
// misses so far (registrations made, or refused); none off the network
// path, except where only the origins' registrations are refused
void expectRegs(int misses, const char *when) {
  bool net = t_o.path == PATH_NET || originRefused(CmiMyNode());
  if (g_allocBases.load() != (net ? misses : 0))
    fail("%s: %d registration misses, expected %d", when, g_allocBases.load(),
         net ? misses : 0);
}
void next() {
  switch (++step) {
  case 1:
    put(A, 1);
    break;
  case 2:
    expectRegs(1, "two puts from one source");
    g_ops.freeDevice(A);
    A2 = devAlloc(4096);
    sameAddress = A2 == A;
    put(A2, 2);
    break;
  case 3:
    expectRegs(2, "a put from a new allocation");
    B = devAlloc(4096);
    C = devAlloc(4096);
    D = devAlloc(4096);
    put(B, 3);
    break;
  case 4:
    put(C, 4);
    break;
  case 5:
    put(D, 5);
    break;
  case 6:
    expectRegs(5, "puts from three more sources");
    put(B, 6);
    break;
  default:
    expectRegs(g_regCacheMax == 2 ? 6 : 5, "the first of them again");
    sendOp(0, OP_DONE, 0, sameAddress);
    break;
  }
}
// the owner acknowledged the put and its local counter fired
void tryNext() {
  if (!waiting || acks < step + 1 || t_o.localFired < step + 1) return;
  waiting = false;
  next();
}
void on(Msg *m) {
  switch (m->op) {
  case OP_START: // origin
    t_o.att = CmiAttachTarget(&m->t);
    t_o.able = true;
    A = devAlloc(4096);
    t_o.path = myPath(true);
    checkPath(true);
    put(A, 0);
    break;
  case OP_ROUND: // origin: the owner checked a put
    acks = m->round;
    tryNext();
    break;
  case OP_GO: // origin: the put's local fired
    tryNext();
    break;
  case OP_DONE: // owner
    sameAddress = m->a;
    if (seen != kPuts) fail("the owner checked %d puts of %d", seen, kPuts);
    sendOp(lastPe(), OP_FINISH);
    break;
  case OP_FINISH: // origin
    CmiDetachTarget(t_o.att, [](void *) { sendOp(0, OP_DETACHED); }, nullptr);
    break;
  case OP_DETACHED:
    CmiRegionDestroy(r, 0, destroyed, nullptr);
    CmiCounterDestroy(c, 0, destroyed, nullptr);
    break;
  }
}
void start() {
  mem = CmiRegionAlloc(4096, CMI_MEM_DEVICE, t_dev, 0, &r);
  c = CmiCounterCreate(1, CmiCounterActionFn(onPut, nullptr),
                       CMI_COUNTER_AUTO_REARM);
  Msg *m = newMsg(OP_START);
  m->t = CmiTargetMake(r, CMI_PIECE_ALL, c);
  send(lastPe(), m);
}
} // namespace regc

// --------------------------------------------------------------- flush
namespace fl {
// Owner: a device region of four pieces, counter A (an action), Z (no
// action) and Y (no action, N = 2, which never fires). The origin (last PE)
// puts into piece 0 without a counter, then into piece 1 with Z, then into
// piece 2 with A, then into piece 3 with Y; the owner checks this process's
// flushes after each (doc: "The GPUDirect flush"): one in the
// CmiRegionLandedUncounted that counts the put without a counter, one in
// the CmiCounterValue that finds Z complete, one before A's action, and one
// in the CmiCounterLanded that counts Y's put; none in a second call of
// each.
CmiRegion r;
CmiCounter A, Z, Y;
void *mem;
int path, dones;
CmiAttachment att[4];
int netFlushes(int k) {
  return path == PATH_NET && flushExpected() ? k : 0;
}
void destroyed(void *) {
  if (++dones == 4)
    finish(flushExpected()
               ? "flushes: one at a landed count of a put without a counter, "
                 "one at a read of a counter with no action, one before an "
                 "action, one at a counter's landed count"
               : "no flush is set in this device table; none was called");
}
void put(int piece) {
  fillDev(t_o.src, piece, 0, 4096);
  t_o.able = accepted(CmiPut(att[piece], 0, t_o.src, 4096, nullptr,
                             localCounter(), myStream()), "a device put");
  if (!t_o.able) fail("flush needs a device path");
  goWhenFired(piece + 1);
}
void onA(void *, CmiCounter) {
  checkFlushes(netFlushes(3), t_dev, "counter A's action");
  expectBytes((char *)mem + 2 * 4096, true, 2, 0, 4096, "piece 2");
  Msg *r3 = newMsg(OP_ROUND, 3);
  r3->t = CmiTargetMake(r, 3, Y);
  send(lastPe(), r3);
}
void on(Msg *m) {
  switch (m->op) {
  case OP_START: // origin
    att[0] = CmiAttachTarget(&m->t);
    att[1] = CmiAttachTarget(&m->t2);
    t_o.src = devAlloc(4096);
    t_o.path = myPath(true);
    checkPath(true);
    put(0);
    break;
  case OP_GO: // origin: a put's local fired
    sendOp(0, OP_DONE, t_o.localFired, t_o.path);
    break;
  case OP_DONE: // owner
    path = m->a;
    if (m->round == 1) {
      // a put without a counter: landed (through another process: counted
      // where it lands); the call that counts a network put flushes
      waitUntil([] {
        return path == PATH_LOCAL || CmiRegionLandedUncounted(r) >= 1;
      }, [] {
        checkFlushes(netFlushes(1), t_dev,
                     "the landed count of a put without a counter");
        (void)CmiRegionLandedUncounted(r);
        checkFlushes(netFlushes(1), t_dev, "a second landed count");
        expectBytes(mem, true, 0, 0, 4096, "piece 0");
        sendOp(lastPe(), OP_ROUND, 1);
      });
    } else if (m->round == 2) {
      waitUntil([] { return CmiCounterValue(Z) <= 0; }, [] {
        checkFlushes(netFlushes(2), t_dev, "the read that found Z complete");
        (void)CmiCounterValue(Z);
        checkFlushes(netFlushes(2), t_dev, "a second read of Z");
        expectBytes((char *)mem + 4096, true, 1, 0, 4096, "piece 1");
        Msg *r2 = newMsg(OP_ROUND, 2);
        r2->t = CmiTargetMake(r, 2, A);
        send(lastPe(), r2);
      });
    } else if (m->round == 4) {
      // Y's round never completes; its landed count shows the put
      waitUntil([] { return CmiCounterLanded(Y) >= 1; }, [] {
        checkFlushes(netFlushes(4), t_dev, "the landed count of Y");
        (void)CmiCounterLanded(Y);
        checkFlushes(netFlushes(4), t_dev, "a second landed count of Y");
        expectBytes((char *)mem + 3 * 4096, true, 3, 0, 4096, "piece 3");
        sendOp(lastPe(), OP_FINISH);
      });
    }
    break;
  case OP_ROUND: // origin
    if (m->round >= 2) att[m->round] = CmiAttachTarget(&m->t);
    put(m->round);
    break;
  case OP_FINISH: // origin
    CmiDetachTargets(att, 4, [](void *) { sendOp(0, OP_DETACHED); }, nullptr);
    break;
  case OP_DETACHED:
    CmiRegionDestroy(r, 0, destroyed, nullptr);
    CmiCounterDestroy(A, 0, destroyed, nullptr);
    CmiCounterDestroy(Z, 0, destroyed, nullptr);
    CmiCounterDestroy(Y, 0, destroyed, nullptr);
    break;
  }
}
void start() {
  mem = CmiRegionAlloc(4 * 4096, CMI_MEM_DEVICE, t_dev, 0, &r);
  for (int i = 0; i < 4; i++) CmiRegionAddPiece(r, i * 4096, 4096, nullptr, 0);
  A = CmiCounterCreate(1, CmiCounterActionFn(onA, nullptr), 0);
  Z = CmiCounterCreate(1, CmiCounterActionNone(), 0);
  Y = CmiCounterCreate(2, CmiCounterActionNone(), 0);
  Msg *m = newMsg(OP_START);
  m->t = CmiTargetMake(r, 0, nullptr);
  m->t2 = CmiTargetMake(r, 1, Z);
  send(lastPe(), m);
}
} // namespace fl

// ---------------------------------------------------------------- move
namespace mv {
// A counter moved in a partial round: the owner's counter has N = 4, and
// the origin (last PE) puts into the first two of four pieces of a device
// region through one target. Once both have landed, and the origin's
// registration has been applied (it attached to the region and to probe
// counter P in one call, and its detach from P has called back, as in
// detach_all), the owner destroys the region (the origin is still attached,
// so the destroy waits) and moves the counter. The move flushes the network
// writes of the partial round; the region's destroy, once the origin
// detaches, flushes its device again before its done callback. The counter
// made from the state completes its round with CmiCounterContribute.
CmiRegion r;
CmiCounter c, c2, P;
void *mem;
int path, dones, moveFlushes;
void destroyed(void *) {
  if (++dones == 3) finish("a move in a partial round flushed its writes");
}
void regionDone(void *) {
  checkFlushes(moveFlushes + regionFlushes(), t_dev, "the region's destroy");
  g_ops.freeDevice(mem);
  destroyed(nullptr);
}
void onFire(void *, CmiCounter) { fail("the moved counter's round fired"); }
void onMoved(void *, CmiCounter) {
  CmiCounterDestroy(c2, 0, destroyed, nullptr);
}
void on(Msg *m) {
  switch (m->op) {
  case OP_START: { // origin
    CmiTarget both[2] = {m->t, m->t2};
    CmiAttachment out[2];
    CmiAttachTargets(both, 2, out);
    t_o.att = out[0];
    t_o.att2 = out[1];
    t_o.able = true;
    t_o.src = devAlloc(2 * 4096);
    fillDev(t_o.src, 0, 0, 4096);
    fillDev((char *)t_o.src + 4096, 1, 0, 4096);
    for (int i = 0; i < 2; i++)
      if (CmiPut(t_o.att, i * 4096, (char *)t_o.src + i * 4096, 4096, nullptr,
                 localCounter(), myStream()) != CMI_REGION_OK)
        fail("move needs a device path");
    t_o.path = myPath(true);
    checkPath(true);
    goWhenFired(2);
    break;
  }
  case OP_GO: // origin: both puts' locals fired
    CmiDetachTarget(t_o.att2, [](void *) { sendOp(0, OP_DONE, 0, t_o.path); },
                    nullptr);
    break;
  case OP_DONE: // owner
    path = m->a;
    CmiCounterDestroy(P, 0, destroyed, nullptr);
    // CmiCounterValue, not CmiCounterLanded, which would flush: c has an
    // action, and its value flushes nothing
    waitUntil([] { return CmiCounterValue(c) <= 2; }, [] {
      CmiRegionDestroy(r, 0, regionDone, nullptr);
      CmiCounterState st;
      CmiCounterMove(c, &st);
      checkFlushes(path == PATH_NET && flushExpected() ? 1 : 0, t_dev,
                   "CmiCounterMove after 2 of 4 network puts");
      moveFlushes = g_flushes.load();
      expectBytes(mem, true, 0, 0, 4096, "piece 0 after the move");
      expectBytes((char *)mem + 4096, true, 1, 0, 4096,
                  "piece 1 after the move");
      c2 = CmiCounterCreateFrom(&st, CmiCounterActionFn(onMoved, nullptr), 0);
      CmiCounterContribute(c2, 2);
      sendOp(lastPe(), OP_FINISH);
    });
    break;
  case OP_FINISH: // origin
    CmiDetachTarget(t_o.att, nullptr, nullptr);
    break;
  }
}
void start() {
  mem = devAlloc(4 * 4096);
  r = CmiRegionCreate(mem, 4 * 4096, CMI_MEM_DEVICE, t_dev, 0);
  c = CmiCounterCreate(4, CmiCounterActionFn(onFire, nullptr), 0);
  P = CmiCounterCreate(1, CmiCounterActionNone(), 0);
  Msg *m = newMsg(OP_START);
  m->t = CmiTargetMake(r, CMI_PIECE_ALL, c);
  m->t2 = CmiTargetMake(nullptr, CMI_PIECE_ALL, P);
  send(lastPe(), m);
}
} // namespace mv

// ------------------------------------------------------------ staging_pool
namespace pool {
// Two origins of one process (the last PE and the one before it) take
// turns: round r is put by originPe(r), three pieces of one device region
// in one handler, into counter N = 3. Rounds 0 and 1: 24 MiB pieces (32 MiB
// pinned buffers); rounds 2 and 3: 12 MiB (16 MiB buffers). Staged, each
// process has one pool, with at most 64 MiB of unused buffers; its pinned
// allocations and frees after each round (kAllocs, kFrees):
//   round 0: three taken, two kept (64 MiB), one freed: 3 and 1
//   round 1, the other PE: the two kept reused, one allocated, one freed:
//     4 and 2 (a pool per PE would allocate three, and keep 128 MiB)
//   round 2: three 16 MiB taken; the two 32 MiB freed to keep them: 7, 4
//   round 3, the other PE: the three kept reused: 7 and 4
//   round 4: three 32 MiB taken; the three 16 MiB freed to keep two of
//     them, the third freed: 10 and 8
//   round 5, the other PE: three 16 MiB taken; the two 32 MiB, which the
//     first PE allocated, freed by this PE to keep them: 13 and 10
// Checked in the origins' process once a round's local counters have
// fired, and in the owner's at each firing; the owner holds its copies'
// completions until the round's three copies are issued, so that it takes
// three buffers at once too. None on any other path. The owner checks
// every byte. The region is on the device that is not current on the
// owner's PE (with two), so the owner's copies run on that device's runtime
// stream.
const int kRounds = 6;
const int kAllocs[kRounds] = {3, 4, 7, 7, 10, 13};
const int kFrees[kRounds] = {1, 2, 4, 4, 8, 10};
const int kMiB[kRounds] = {24, 24, 12, 12, 24, 12};
size_t bytes(int round) { return (size_t)kMiB[round] << 20; }
int originPe(int round) { return lastPe() - 1 + round % 2; }
CmiRegion r;
CmiCounter c;
void *mem;
int dones, fired, nextRound, detached;
thread_local CmiTarget t_target; // an origin's copy, for the next origin
thread_local int t_puts;         // an origin's puts so far
bool staged() { return g_expect == EXPECT_STAGED; }
void destroyed(void *) {
  if (++dones == 2)
    finish("two origins of one process take turns: three 24 MiB puts from "
           "one handler each, then three 12 MiB puts each, then 24 MiB and "
           "12 MiB again");
}
// this process's pinned allocations and frees once round `round` is done
void checkPool(int round, const char *who) {
  int allocs = staged() ? kAllocs[round] : 0;
  int frees = staged() ? kFrees[round] : 0;
  if (g_pinnedAllocs.load() != allocs || g_pinnedFrees.load() != frees)
    fail("the %s's process after round %d: %d pinned buffers allocated and "
         "%d freed, expected %d and %d", who, round, g_pinnedAllocs.load(),
         g_pinnedFrees.load(), allocs, frees);
  // round 5's origin freed the two buffers round 4's origin allocated
  if (staged() && round == kRounds - 1 && strcmp(who, "origin") == 0 &&
      g_crossFrees.load() != 2)
    fail("the origins' process after round %d: %d pinned buffers freed by a "
         "PE other than the allocating one, expected 2", round,
         g_crossFrees.load());
}
// owner: hold the completions of round `round`'s three copies until all
// three are issued
bool copiesIssued() { return g_stagedOut.load() >= 3 * (nextRound + 1); }
void holdRound(int round) {
  if (!staged()) return;
  nextRound = round;
  t_hold = true;
  waitUntil(copiesIssued, releaseHeld);
}
void putRound(int round) { // origin
  size_t n = bytes(round);
  for (int i = 0; i < 3; i++)
    fillDev((char *)t_o.src + i * n, round * 3 + i, 1, n);
  for (int i = 0; i < 3; i++)
    if (CmiPut(t_o.att, i * n, (char *)t_o.src + i * n, n, nullptr,
               localCounter(), myStream()) != CMI_REGION_OK)
      fail("staging_pool needs a device path");
  t_puts += 3;
}
void startRound(int round, const CmiTarget &t) {
  Msg *m = newMsg(OP_START, round);
  m->t = t;
  send(originPe(round), m);
}
void onRound(void *, CmiCounter) { // owner
  int round = fired++;
  size_t n = bytes(round);
  for (int i = 0; i < 3; i++)
    expectBytes((char *)mem + i * n, true, round * 3 + i, 1, n, "a piece");
  checkPool(round, "owner");
  if (round + 1 < kRounds) holdRound(round + 1);
  sendOp(originPe(round), OP_ROUND, round + 1);
}
void on(Msg *m) {
  switch (m->op) {
  case OP_START: // origin of round m->round
    if (t_o.att == nullptr) {
      t_target = m->t;
      t_o.att = CmiAttachTarget(&m->t);
      t_o.able = true;
      t_o.src = devAlloc(3 * bytes(0));
    }
    t_o.round = m->round;
    putRound(m->round);
    t_o.path = myPath(true);
    checkPath(true);
    break;
  case OP_ROUND: // origin: the owner checked round m->round - 1
    goWhenFired(t_puts);
    break;
  case OP_GO: // origin: its round's three locals fired
    checkPool(t_o.round, "origin");
    if (t_o.round + 1 < kRounds) {
      startRound(t_o.round + 1, t_target);
    } else {
      sendOp(originPe(0), OP_FINISH);
      sendOp(originPe(1), OP_FINISH);
    }
    break;
  case OP_FINISH: // origin
    CmiDetachTarget(t_o.att, [](void *) { sendOp(0, OP_DETACHED); }, nullptr);
    break;
  case OP_DETACHED: // owner
    if (++detached < 2) break;
    CmiRegionDestroy(r, 0, destroyed, nullptr);
    CmiCounterDestroy(c, 0, destroyed, nullptr);
    break;
  }
}
void start() {
  if (CmiNodeOf(originPe(0)) != CmiNodeOf(originPe(1)) ||
      CmiNodeOf(originPe(0)) == 0)
    fail("staging_pool needs two origin PEs in a process other than the "
         "owner's");
  mem = CmiRegionAlloc(3 * bytes(0), CMI_MEM_DEVICE, (t_dev + 1) % g_devices,
                       0, &r);
  c = CmiCounterCreate(3, CmiCounterActionFn(onRound, nullptr),
                       CMI_COUNTER_AUTO_REARM);
  holdRound(0);
  startRound(0, CmiTargetMake(r, CMI_PIECE_ALL, c));
}
} // namespace pool

// --------------------------------------------------------------- noreg
namespace noreg {
// Device memory that the network cannot register is refused, with one
// notice, never sent unregistered. The origin (last PE) puts from a device
// source and gets into a device destination while allocationId fails
// (t_idFail) and while allocationBase ends the allocation one byte early
// (t_shrink); puts from a source registered whole but one byte in, so the
// put runs past the allocation (network only); and puts and gets normally,
// and from host memory with a stream. Through the network the first three
// return CMI_REGION_EUNSUPPORTED with nothing in flight; within the process
// and through IPC every call goes ahead. The owner's counter (N = 1)
// checks each put that went ahead and acknowledges it; the next call waits
// for that and for the local counter.
CmiRegion r;
CmiCounter c;
void *mem;
int seen, dones;
std::vector<unsigned char> hostSrc;
int step, puts, ops, acks;
bool waiting, gotData;
void destroyed(void *) {
  if (++dones == 2)
    finish("device memory with no network registration is refused through "
           "the network only");
}
void onPut(void *, CmiCounter) {
  expectBytes(mem, true, seen, 0, 4096, "a put that went ahead");
  sendOp(lastPe(), OP_ROUND, ++seen);
}
// whether a call the network refuses went ahead, checked against the path
bool wentAhead(int rc, const char *what) {
  bool net = t_o.path == PATH_NET;
  if (rc != (net ? CMI_REGION_EUNSUPPORTED : CMI_REGION_OK))
    fail("%s returned %d through %s", what, rc, pathName(t_o.path));
  if (net && CmiAttachmentInFlight(t_o.att) != 0)
    fail("%s is in flight after its refusal", what);
  return !net;
}
int put(const void *src) {
  return CmiPut(t_o.att, 0, src, 4096, nullptr, localCounter(), myStream());
}
int get() {
  return CmiGet(t_o.dst, 4096, nullptr, t_o.att, 0, localCounter(),
                myStream());
}
void next();
void tryNext() {
  if (!waiting || acks < puts || t_o.localFired < ops) return;
  waiting = false;
  next();
}
// one put or get went ahead: the next step waits for it
void waitFor(bool isPut) {
  puts += isPut;
  ops++;
  waiting = true;
  goWhenFired(ops);
}
void next() {
  bool net = t_o.path == PATH_NET, went;
  for (;;) {
    switch (step++) {
    case 0:
      fillDev(t_o.src, puts, 0, 4096);
      t_idFail = true;
      went = wentAhead(put(t_o.src), "a put while allocationId fails");
      t_idFail = false;
      if (went) return waitFor(true);
      break;
    case 1:
      fillDev(t_o.src, puts, 0, 4096);
      t_shrink = true;
      went = wentAhead(put(t_o.src), "a put past the allocation's end");
      t_shrink = false;
      if (went) return waitFor(true);
      break;
    case 2:
      fillDev(t_o.src, puts, 0, 4096);
      if (put(t_o.src) != CMI_REGION_OK) fail("a put from a whole allocation");
      return waitFor(true);
    case 3: // the source is registered: one byte in runs past it
      if (net && put((char *)t_o.src + 1) != CMI_REGION_EUNSUPPORTED)
        fail("a put past a registered allocation went ahead");
      break;
    case 4:
      for (size_t i = 0; i < 4096; i++) hostSrc[i] = pat(puts, 0, i);
      if (put(hostSrc.data()) != CMI_REGION_OK)
        fail("a put from host memory with a stream");
      return waitFor(true);
    case 5:
      t_idFail = true;
      went = wentAhead(get(), "a get while allocationId fails");
      t_idFail = false;
      if (went) return waitFor(false);
      break;
    case 6:
      t_shrink = true;
      went = wentAhead(get(), "a get past the allocation's end");
      t_shrink = false;
      if (went) return waitFor(false);
      break;
    case 7:
      if (get() != CMI_REGION_OK) fail("a get into a whole allocation");
      gotData = true;
      return waitFor(false);
    default:
      if (gotData) expectBytes(t_o.dst, true, puts - 1, 0, 4096, "the get");
      if (puts != (net ? 2 : 4))
        fail("%d puts went ahead through %s", puts, pathName(t_o.path));
      CmiDetachTarget(t_o.att, [](void *) { sendOp(0, OP_DETACHED, 0, puts); },
                      nullptr);
      return;
    }
  }
}
void on(Msg *m) {
  switch (m->op) {
  case OP_START: // origin
    t_o.att = CmiAttachTarget(&m->t);
    t_o.src = devAlloc(4096);
    t_o.dst = devAlloc(4096);
    hostSrc.assign(4096, 0);
    t_o.able = true;
    t_o.path = myPath(true);
    checkPath(true);
    next();
    break;
  case OP_ROUND: // origin: the owner checked a put
    acks = m->round;
    tryNext();
    break;
  case OP_GO: // origin: the local counter caught up
    tryNext();
    break;
  case OP_DETACHED: // owner
    if (seen != m->a) fail("the owner saw %d puts, the origin made %d", seen,
                           m->a);
    CmiRegionDestroy(r, 0, destroyed, nullptr);
    CmiCounterDestroy(c, 0, destroyed, nullptr);
    break;
  }
}
void start() {
  mem = CmiRegionAlloc(4096, CMI_MEM_DEVICE, t_dev, 0, &r);
  c = CmiCounterCreate(1, CmiCounterActionFn(onPut, nullptr),
                       CMI_COUNTER_AUTO_REARM);
  Msg *m = newMsg(OP_START);
  m->t = CmiTargetMake(r, CMI_PIECE_ALL, c);
  send(lastPe(), m);
}
} // namespace noreg

// ------------------------------------------------------ freed_in_flight
namespace fif {
// A device source freed, and another allocation made over its address,
// while a put from it through the network is in flight: the next put from
// that address aborts (the registration cache's entry of the freed
// allocation still has the put in flight). The origin (last PE, another
// process) puts from src without local; the put is issued from its
// scheduler, so it is in flight when CmiPut returns, and the rest runs in
// the same handler. It frees src, allocates again (the mock returns the
// block it freed last to the next allocation of its size), and puts from
// the new allocation at src's address. The CTest entry matches the abort.
CmiRegion r;
CmiCounter c;
void onPut(void *, CmiCounter) { fail("a put reached the owner"); }
void on(Msg *m) {
  if (m->op != OP_START) return;
  t_o.att = CmiAttachTarget(&m->t);
  void *src = devAlloc(4096);
  fillDev(src, 0, 0, 4096);
  int rc = CmiPut(t_o.att, 0, src, 4096, nullptr, nullptr, myStream());
  t_o.path = myPath(rc == CMI_REGION_OK);
  if (t_o.path != PATH_NET)
    fail("the put took %s (rc %d), not the network", pathName(t_o.path), rc);
  if (CmiAttachmentInFlight(t_o.att) != 1)
    fail("%d transfers in flight after the put, expected 1",
         CmiAttachmentInFlight(t_o.att));
  uintptr_t old = (uintptr_t)src;
  g_ops.freeDevice(src);
  void *again = devAlloc(4096);
  if ((uintptr_t)again != old)
    fail("the mock's allocation after a free is at %p, not at the freed "
         "source's %p", again, (void *)old);
  CmiPrintf("region_device_mixed freed_in_flight: putting from %p, over the "
            "freed source at %p\n", again, (void *)old);
  rc = CmiPut(t_o.att, 0, again, 4096, nullptr, nullptr, myStream());
  fail("the put from an allocation over a source in flight returned %d", rc);
}
void start() {
  CmiRegionAlloc(4096, CMI_MEM_DEVICE, t_dev, 0, &r);
  c = CmiCounterCreate(1, CmiCounterActionFn(onPut, nullptr),
                       CMI_COUNTER_AUTO_REARM);
  Msg *m = newMsg(OP_START);
  m->t = CmiTargetMake(r, CMI_PIECE_ALL, c);
  send(lastPe(), m);
}
} // namespace fif

// --------------------------------------------------------- stream_after
namespace sa {
// Work the handler queues on the stream after a device put or get (the
// mock: every copy and completion of a PE runs in issue order, so this is
// deterministic). Within the process and through IPC the transfer's copy
// is queued at the call, before that work; through the network the
// transfer is issued at the batch's completion, after it. The origin (last
// PE) gets piece 0 (pattern (0, 0)) into dst, which held (9, 9), and then
// copies dst to the host on the same stream: the copy reads the get's data,
// or through the network the old dst. It then fills src on the stream
// with (1, 0), puts it into piece 1 (counter N = 1), and overwrites src on
// the stream with (2, 0) at once, which the header forbids before local's
// decrement: the owner finds (1, 0), or through the network (2, 0).
CmiRegion r;
CmiCounter c;
void *mem;
int dones;
std::vector<unsigned char> hostCopy, fill, junk;
void destroyed(void *) {
  if (++dones == 2)
    finish("work queued after a put or get ran in each path's order");
}
bool net(int node) { return expectedPath(node) == PATH_NET; }
void fillHost(std::vector<unsigned char> &v, int round) {
  v.resize(4096);
  for (size_t i = 0; i < 4096; i++) v[i] = pat(round, 0, i);
}
void onPut(void *, CmiCounter) {
  expectBytes((char *)mem + 4096, true, net(CmiNodeOf(lastPe())) ? 2 : 1, 0,
              4096, "the piece written by a put whose src was overwritten");
  sendOp(lastPe(), OP_FINISH);
}
void on(Msg *m) {
  switch (m->op) {
  case OP_START: { // origin
    CmiTarget both[2] = {m->t, m->t2};
    CmiAttachment out[2];
    CmiAttachTargets(both, 2, out);
    t_o.att = out[0];
    t_o.att2 = out[1];
    t_o.able = true;
    t_o.src = devAlloc(4096);
    t_o.dst = devAlloc(4096);
    std::vector<unsigned char> old(4096);
    for (size_t i = 0; i < 4096; i++) old[i] = pat(9, 9, i);
    devCopy(t_o.dst, old.data(), 4096);
    hostCopy.assign(4096, 0);
    if (CmiGet(t_o.dst, 4096, nullptr, t_o.att, 0, localCounter(),
               myStream()) != CMI_REGION_OK)
      fail("stream_after needs a device path");
    if (g_ops.copyAsync(hostCopy.data(), t_o.dst, 4096, myStream()) < 0)
      fail("the copy after the get");
    t_o.path = myPath(true);
    checkPath(true);
    goWhenFired(1);
    break;
  }
  case OP_GO: // origin: the get's local fired
    if (t_o.localFired == 1) {
      for (size_t i = 0; i < 4096; i++) {
        // staged or through the network, the get is issued after the copy
        bool after = t_o.path == PATH_NET || t_o.path == PATH_STAGED;
        unsigned char want = after ? pat(9, 9, i) : pat(0, 0, i);
        if (hostCopy[i] != want)
          fail("the copy queued after the get through %s: byte %zu is %d, "
               "expected %d", pathName(t_o.path), i, hostCopy[i], want);
      }
      expectBytes(t_o.dst, true, 0, 0, 4096, "dst once local fired");
      fillHost(fill, 1);
      fillHost(junk, 2);
      if (g_ops.copyAsync(t_o.src, fill.data(), 4096, myStream()) < 0 ||
          CmiPut(t_o.att2, 0, t_o.src, 4096, nullptr, localCounter(),
                 myStream()) != CMI_REGION_OK ||
          g_ops.copyAsync(t_o.src, junk.data(), 4096, myStream()) < 0)
        fail("the fill, the put or the overwrite");
    } else {
      CmiAttachment v[2] = {t_o.att, t_o.att2};
      CmiDetachTargets(v, 2, [](void *) { sendOp(0, OP_DETACHED); }, nullptr);
    }
    break;
  case OP_FINISH: // origin: the owner checked the put
    goWhenFired(2);
    break;
  case OP_DETACHED:
    CmiRegionDestroy(r, 0, destroyed, nullptr);
    CmiCounterDestroy(c, 0, destroyed, nullptr);
    break;
  }
}
void start() {
  if (g_native) fail("stream_after checks the mock's order");
  mem = CmiRegionAlloc(2 * 4096, CMI_MEM_DEVICE, t_dev, 0, &r);
  CmiRegionAddPiece(r, 0, 4096, nullptr, 0);
  CmiRegionAddPiece(r, 4096, 4096, nullptr, 0);
  std::vector<unsigned char> h(4096);
  for (size_t i = 0; i < 4096; i++) h[i] = pat(0, 0, i);
  devCopy(mem, h.data(), 4096);
  c = CmiCounterCreate(1, CmiCounterActionFn(onPut, nullptr), 0);
  Msg *m = newMsg(OP_START);
  m->t = CmiTargetMake(r, 0, nullptr);
  m->t2 = CmiTargetMake(r, 1, c);
  send(lastPe(), m);
}
} // namespace sa

// ----------------------------------------------------------------- main
static void (*g_start)() = nullptr;

static CmiStartFn mymain(int argc, char **argv) {
  (void)argc;
  (void)argv;
  CpvInitialize(int, msgIdx);
  CpvAccess(msgIdx) = CmiRegisterHandler(msgHandler);
  if (CmiMyRank() == 0) {
    CmiPrintf("region_device_mixed: process %d sees %d devices\n", CmiMyNode(),
              g_devices);
    CmiRegionSetQdHook(qdHook);
    if (g_noIpcOps && CmiMyNode() != 0) {
      g_ops.ipcOpen = nullptr;
      g_ops.ipcClose = nullptr;
    }
    if (g_noRegOps && CmiMyNode() != 0) {
      g_ops.allocationBase = nullptr;
      g_ops.allocationId = nullptr;
    }
    CmiRegionSetDeviceOps(&g_ops);
#if CMK_CUDA && defined(CUDART_VERSION) && CUDART_VERSION >= 11030
    // the GPUDirect write ordering per device: below Owner, the native
    // table's flushRemoteWrites calls cudaDeviceFlushGPUDirectRDMAWrites
    for (int d = 0; g_showDev && g_native && d < g_devices; d++) {
      int o = -1;
      (void)cudaDeviceGetAttribute(&o, cudaDevAttrGPUDirectRDMAWritesOrdering,
                                   d);
      CmiPrintf("region_device_mixed show_dev: process %d device %d "
                "GPUDirectRDMAWritesOrdering %d (Owner is %d)\n", CmiMyNode(),
                d, o, (int)cudaGPUDirectRDMAWritesOrderingOwner);
    }
#endif
    if (g_expect == EXPECT_DEFAULT)
      g_expect = CmiIpcEnabled() && !g_openFail && !g_noExport &&
                         !g_hideDevice && !g_noIpcOps && !g_pastAlloc &&
                         !g_ipcOff
                     ? EXPECT_IPC
                 : g_noRegOps ? EXPECT_FALLBACK
                 : g_nordma ? EXPECT_STAGED
                            : EXPECT_NETWORK;
  }
  CmiNodeBarrier();
  t_dev = myDev();
  setDevice(t_dev);
  if (CmiMyPe() == 0) {
    if (npes() < 2) fail("needs at least 2 PEs");
    CmiPrintf("region_device_mixed %s: %d processes, %d PEs, origins in other "
              "processes expect %s\n", g_mode, CmiNumNodes(), CmiNumPes(),
              g_expect == EXPECT_IPC ? "IPC"
              : g_expect == EXPECT_NETWORK ? "the network"
              : g_expect == EXPECT_FALLBACK ? "the fallback"
              : g_expect == EXPECT_STAGED ? "staging through host memory"
              : g_expect == EXPECT_MIXED_PATHS ? "IPC and the network"
                                               : "any path");
    g_start();
  }
  return 0;
}

// --------------------------------------------------------- refused_rdma
namespace rrdma {
void start() {
  void *p = devAlloc(4096);
  char info[CMK_NOCOPY_DIRECT_BYTES + 64];
  CmiSetRdmaBufferInfo(info, p, 4096, CMK_BUFFER_REG);
  fail("CmiSetRdmaBufferInfo returned for device memory whose registration "
       "the network refused");
}
void on(Msg *) {}
} // namespace rrdma

// ---------------------------------------------------------- refused_real
// A page with no access, which ibv refuses to register (EFAULT), without the
// test hook: CmiSetRdmaBufferInfo aborts with LCI's own message. A provider
// that registers it (tcp) gets "refused_real skipped".
namespace rreal {
void start() {
#ifdef _WIN32
  CmiPrintf("region_device_mixed refused_real skipped: no PROT_NONE mapping "
            "on Windows\n");
#else
  void *p = mmap(nullptr, 4096, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
  if (p == MAP_FAILED) fail("mmap of a PROT_NONE page");
  char info[CMK_NOCOPY_DIRECT_BYTES + 64];
  CmiSetRdmaBufferInfo(info, p, 4096, CMK_BUFFER_REG);
  CmiPrintf("region_device_mixed refused_real skipped: the network "
            "registered a page with no access\n");
#endif
  finish("refused_real skipped");
}
void on(Msg *) {}
} // namespace rreal

struct Case {
  const char *name;
  void (*start)();
  void (*on)(Msg *);
};
static const Case kCases[] = {
    {"mixed", mixed::start, mixed::on},
    {"get", getm::start, getm::on},
    {"nocounter", nocount::start, nocount::on},
    {"two_regions", two::start, two::on},
    {"refcount", refc::start, refc::on},
    {"detach_all", dall::start, dall::on},
    {"qd", qd::start, qd::on},
    {"sequence", seq::start, seq::on},
    {"local_order", lorder::start, lorder::on},
    {"regcache", regc::start, regc::on},
    {"flush", fl::start, fl::on},
    {"noreg", noreg::start, noreg::on},
    {"move", mv::start, mv::on},
    {"stream_after", sa::start, sa::on},
    {"staging_pool", pool::start, pool::on},
    {"owner_hold", ohold::start, ohold::on},
    {"move_early", mearly::start, mearly::on},
    {"freed_in_flight", fif::start, fif::on},
    {"refused_rdma", rrdma::start, rrdma::on},
    {"refused_real", rreal::start, rreal::on},
};

int main(int argc, char **argv) {
  for (int i = 1; i < argc; i++) {
    if (strcmp(argv[i], "native") == 0) g_native = true;
    if (strncmp(argv[i], "rounds=", 7) == 0) g_rounds = atoi(argv[i] + 7);
    if (strcmp(argv[i], "region=host") == 0) g_hostRegion = true;
    if (strcmp(argv[i], "open_fail") == 0) g_openFail = true;
    if (strncmp(argv[i], "open_fail=", 10) == 0) {
      g_openFail = true;
      g_openFailNode = atoi(argv[i] + 10);
    }
    if (strcmp(argv[i], "expect=network") == 0) g_expect = EXPECT_NETWORK;
    if (strcmp(argv[i], "expect=mixed_paths") == 0)
      g_expect = EXPECT_MIXED_PATHS;
    if (strcmp(argv[i], "+nordma") == 0) g_nordma = true;
    if (i + 1 < argc &&
        strcmp(argv[i], "+region_test_refuse_device_reg") == 0)
      g_refuseNode = atoi(argv[i + 1]);
    if (i + 1 < argc &&
        strcmp(argv[i], "+region_test_refuse_lci_device") == 0)
      g_refuseLciDevice = atoi(argv[i + 1]);
    if (i + 1 < argc && strcmp(argv[i], "+region_device_ipc") == 0 &&
        strcmp(argv[i + 1], "off") == 0)
      g_ipcOff = true;
    if (strcmp(argv[i], "no_flush") == 0) g_noFlush = true;
    if (strcmp(argv[i], "shared_src") == 0) g_sharedSrc = true;
    if (strcmp(argv[i], "show_dev") == 0) g_showDev = true;
    if (strcmp(argv[i], "region_dev=other") == 0) g_regionOtherDev = true;
    if (i + 1 < argc && strcmp(argv[i], "+region_device_reg_cache") == 0)
      g_regCacheMax = atoi(argv[i + 1]);
    if (strncmp(argv[i], "device=", 7) == 0) g_forceDevice = atoi(argv[i] + 7);
    if (strncmp(argv[i], "bytes=", 6) == 0)
      g_seqBytes = (size_t)strtoull(argv[i] + 6, nullptr, 10);
    if (strcmp(argv[i], "no_export") == 0) g_noExport = true;
    if (strcmp(argv[i], "hide_device") == 0) g_hideDevice = true;
    if (strcmp(argv[i], "expect=ipc") == 0) g_expect = EXPECT_IPC;
    if (strcmp(argv[i], "expect=fallback") == 0) g_expect = EXPECT_FALLBACK;
    if (strcmp(argv[i], "expect=any") == 0) g_expect = EXPECT_ANY;
    if (strcmp(argv[i], "no_ipc_ops") == 0) g_noIpcOps = true;
    if (strcmp(argv[i], "past_alloc") == 0) g_pastAlloc = true;
    if (strcmp(argv[i], "no_reg_ops") == 0) g_noRegOps = true;
    if (strcmp(argv[i], "expect=staged") == 0) g_expect = EXPECT_STAGED;
    for (const Case &c : kCases)
      if (g_start == nullptr && strcmp(argv[i], c.name) == 0) {
        g_mode = c.name;
        g_start = c.start;
        g_on = c.on;
      }
  }
  if (g_start == nullptr) {
    fprintf(stderr, "region_device_mixed: name a case:");
    for (const Case &c : kCases) fprintf(stderr, " %s", c.name);
    fprintf(stderr, " (and `native` for CmiDeviceOpsNative)\n");
    return 1;
  }
  g_base = g_native ? CmiDeviceOpsNative() : CmiDeviceOpsMock();
  if (g_base == nullptr) {
    fprintf(stderr, "region_device_mixed: this build has no CUDA or HIP\n");
    return 1;
  }
  if (g_native) {
    g_devices = g_base->numDevices != nullptr ? g_base->numDevices() : 0;
    if (g_devices < 1) {
      printf("region_device_mixed: no device (skipped)\n");
      return 77;
    }
  }
  g_ops = *g_base;
  g_ops.ipcOpen = wIpcOpen;
  g_ops.ipcGetHandle = wIpcGetHandle;
  g_ops.allocationBase = wAllocationBase;
  g_ops.allocationId = g_base->allocationId ? wAllocationId : nullptr;
  g_ops.deviceKey = wDeviceKey;
  g_ops.onComplete = wOnComplete;
  g_ops.copyAsync = wCopyAsync;
  g_ops.allocPinned = wAllocPinned;
  g_ops.runtimeStream = wRuntimeStream;
  g_ops.ipcClose = g_base->ipcClose ? wIpcClose : nullptr;
  g_ops.freePinned = wFreePinned;
  g_ops.flushRemoteWrites =
      g_base->flushRemoteWrites && !g_noFlush ? wFlush : nullptr;
  // a run that hangs or aborts still shows what it printed
  setvbuf(stdout, nullptr, _IONBF, 0);
  ConverseInit(argc, argv, (CmiStartFn)mymain, 0, 0);
  return 0;
}
