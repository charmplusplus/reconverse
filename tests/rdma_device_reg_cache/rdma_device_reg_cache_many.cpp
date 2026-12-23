// The registrations of device buffers that CmiSetRdmaBufferInfo keeps
// (doc/internals/rdma.md), with more entries than one miss checks, through a
// device table whose allocations the test places itself (the mock's
// operations otherwise), so addresses and overlaps are chosen:
//   kept > 200: every listed entry is checked within two misses (round
//               robin), and a miss removes the entries over its
//               allocation's range: one at the same base, one below it that
//               runs into it, one inside it; in an allocation over the
//               whole-allocation limit (1 MiB here), an entry covers one
//               buffer, and two buffers that overlap replace each other's
//               entry, one in use staying registered until its last user
//   kept == 3:  a full cache evicts the least recently used idle entry
// Registrations only, no transfer; both processes do the same. A miss that
// makes no entry comes from a probe: a buffer that runs past the end of its
// allocation, which is registered per call.
//
// Usage: <launcher> -n 2 ./rdma_device_reg_cache_many <kept> +pe 2
//        +nocopy_device_reg_cache <kept> +nocopy_device_reg_whole_max_mb 1
#include "conv-rdma.h"
#include "conv-region.h"
#include <converse.h>
#include <map>
#include <stdlib.h>
#include <string.h>

static const size_t kSlot = 65536;
// More than one miss checks (kDeviceRegChecks in src/conv-rdma.cpp, 128), and
// fewer than two do.
static const int kEntries = 200;
static char *pool; // 2 * kEntries slots, then the probe's and the large one's
static char *probe;
struct Alloc {
  size_t bytes;
  uint64_t id;
};
static std::map<uintptr_t, Alloc> allocs;
static uint64_t serial;
static CmiDeviceOps table;

static std::map<uintptr_t, Alloc>::iterator findAlloc(const void *p) {
  uintptr_t a = (uintptr_t)p;
  auto it = allocs.upper_bound(a);
  if (it == allocs.begin()) return allocs.end();
  --it;
  return a - it->first < it->second.bytes ? it : allocs.end();
}
static int tPointerDevice(const void *p) {
  return findAlloc(p) == allocs.end() ? CMI_DEVICE_NONE : 0;
}
static int tAllocationBase(const void *p, uintptr_t *base, size_t *bytes) {
  auto it = findAlloc(p);
  if (it == allocs.end()) return -1;
  *base = it->first;
  *bytes = it->second.bytes;
  return 0;
}
static int tAllocationId(const void *p, uint64_t *id) {
  auto it = findAlloc(p);
  if (it == allocs.end()) return -1;
  *id = it->second.id;
  return 0;
}

// An allocation of bytes at off bytes into the pool, with a new id.
static char *place(size_t off, size_t bytes) {
  char *p = pool + off;
  allocs[(uintptr_t)p] = Alloc{bytes, ++serial};
  return p;
}
static void unplace(char *p) { allocs.erase((uintptr_t)p); }

// Registers [p, p + bytes) and releases it; the backend registration it got.
static void *mrOf(const CmiNcpyBuffer &b) {
  void *mr;
  memcpy(&mr, b.layerInfo + CmiGetRdmaCommonInfoSize(), sizeof(mr));
  return mr;
}
static void *use(char *p, int bytes = 1024) {
  CmiNcpyBuffer b(p, bytes, CMK_BUFFER_REG, CMK_BUFFER_NODEREG);
  void *mr = mrOf(b);
  b.deregisterMem();
  return mr;
}
static long made() { return CmiDeviceRegistrationsMade(); }
static long held() { return CmiDeviceRegistrationsHeld(); }
static long released() { return made() - held(); }
static void expect(const char *what, int j, long got, long want) {
  if (got != want)
    CmiAbort("rdma_device_reg_cache_many: process %d, entry %d: %s is %ld, "
             "expected %ld\n", CmiMyNode(), j, what, got, want);
}

static char *e[kEntries];

// Entries at slots 0, 2, ..., 398; the odd slots stay free for overlaps.
static void roundRobin() {
  for (int i = 0; i < kEntries; i++) {
    e[i] = place(2 * i * kSlot, kSlot);
    use(e[i]);
  }
  expect("made", -1, made(), kEntries);
  for (int j = 0; j < kEntries; j++) {
    long r = released();
    unplace(e[j]); // freed, not allocated again
    // each miss checks the next 128 entries after the last one checked, so
    // two reach all 200
    use(probe);
    use(probe);
    expect("registrations released by two misses", j, released() - r, 1);
    // back, for the next j (no identity check: the freed entry's mr was
    // deleted already, and a new one may get its address)
    e[j] = place(2 * j * kSlot, kSlot);
    use(e[j]);
  }
  expect("held", -1, held(), kEntries);
}

// e[j] freed and a larger allocation f placed over its range at fOff; the
// first buffer registered lies past e[j]'s old end, so deviceRegAt does not
// find e[j]'s entry and only the bounded check or the removal on the miss
// can drop it. Whether the bounded check got to it first depends on where
// the round robin stands, so run the mutants: each must abort in some trial.
static void overlapTrial(int j, size_t fOff, size_t fBytes, size_t pOff) {
  long m = made(), r = released();
  unplace(e[j]);
  char *f = place(fOff, fBytes);
  void *mrF = use(pool + pOff);
  expect("made by the miss", j, made() - m, 1);
  expect("released by the miss", j, released() - r, 1);
  expect("held", j, held(), kEntries);
  if (use(f) != mrF)
    CmiAbort("rdma_device_reg_cache_many: entry %d: the start of the new "
             "allocation did not hit its registration\n", j);
  // back as before: a miss whose allocation holds f's entry
  unplace(f);
  e[j] = place(2 * j * kSlot, kSlot);
  r = released();
  use(e[j]);
  expect("released when e[j] came back", j, released() - r, 1);
  expect("held", j, held(), kEntries);
}

static void overlap() {
  for (int j = 0; j < kEntries; j++) {
    size_t at = 2 * j * kSlot;
    // the same base, larger: the new entry's key is the stale entry's
    overlapTrial(j, at, 2 * kSlot, at + kSlot + 512);
    // a base inside e[j]'s old range: e[j] is the entry below that runs
    // into the new allocation; coming back, f's entry lies inside e[j]'s
    overlapTrial(j, at + kSlot / 2, kSlot + kSlot / 2, at + kSlot + 512);
  }
}

// An allocation over the whole-allocation limit (only its first slot is
// memory): an entry per buffer.
static void bufferEntries() {
  char *big = place((2 * kEntries + 1) * kSlot, 2 << 20);
  long m = made(), h = held();
  CmiNcpyBuffer first(big, 1024, CMK_BUFFER_REG, CMK_BUFFER_NODEREG);
  void *m1 = mrOf(first);
  expect("made by the first buffer", -1, made() - m, 1);
  void *m2 = use(big + 512); // overlaps first's entry, which it takes off
  expect("made by the overlapping buffer", -1, made() - m, 2);
  expect("held while the first is in use", -1, held() - h, 2);
  if (m2 == m1)
    CmiAbort("rdma_device_reg_cache_many: the overlapping buffer got the "
             "first one's registration, which does not cover it\n");
  first.deregisterMem(); // its last user
  expect("held after the first's release", -1, held() - h, 1);
  if (use(big + 512) != m2 || use(big + 600, 512) != m2)
    CmiAbort("rdma_device_reg_cache_many: a buffer that the second entry "
             "covers did not hit it\n");
  expect("made by the repeats", -1, made() - m, 2);
  use(big); // overlaps the second's entry again
  expect("made", -1, made() - m, 3);
  expect("held", -1, held() - h, 1);
}

// kept == 3: release order decides which idle entry goes.
static void leastRecentlyUsed() {
  char *a = place(0, kSlot), *b = place(2 * kSlot, kSlot),
       *c = place(4 * kSlot, kSlot), *d = place(6 * kSlot, kSlot);
  void *ma = use(a), *mc;
  use(b);
  mc = use(c);
  if (use(a) != ma) // idle, most recent first: a c b
    CmiAbort("rdma_device_reg_cache_many: a did not hit\n");
  use(d); // full: b goes
  expect("made", -1, made(), 4);
  if (use(a) != ma || use(c) != mc)
    CmiAbort("rdma_device_reg_cache_many: an entry used more recently than "
             "b was evicted for d\n");
  expect("made", -1, made(), 4);
  use(b); // evicted, so a miss
  expect("made", -1, made(), 5);
  expect("held", -1, held(), 3);
}

static void mymain(int argc, char **argv) {
  if (CmiGetArgc(argv) < 2)
    CmiAbort("rdma_device_reg_cache_many: give the number kept\n");
  int kept = atoi(argv[1]);
  if (CmiNumNodes() != 2 || CmiMyNodeSize() != 1)
    CmiAbort("rdma_device_reg_cache_many: needs 2 processes of 1 PE each\n");
  table = *CmiDeviceOpsMock();
  table.pointerDevice = tPointerDevice;
  table.allocationBase = tAllocationBase;
  table.allocationId = tAllocationId;
  CmiRegionSetDeviceOps(&table);
  pool = (char *)malloc((2 * kEntries + 2) * kSlot);
  probe = place(2 * kEntries * kSlot, 512); // a use of 1024 bytes runs past
  if (kept > kEntries) {
    roundRobin();
    overlap();
    bufferEntries();
  } else if (kept == 3) {
    leastRecentlyUsed();
  } else {
    CmiAbort("rdma_device_reg_cache_many: kept is 3 or over 200\n");
  }
  CmiBarrier();
  if (CmiMyPe() == 0) {
    CmiPrintf("rdma_device_reg_cache_many: kept %d PASS\n", kept);
    CmiExit(0);
  }
}

int main(int argc, char **argv) {
  ConverseInit(argc, argv, (CmiStartFn)mymain, 0, 0);
  return 0;
}
