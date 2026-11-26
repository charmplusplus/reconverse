// Regions and counters between processes on one host: the shared counter
// area of a process with host peers (design 5.1), and its host peers'
// mappings of it. See doc/internals/persistent-family.md, "The shared
// counter area".

#include <algorithm>
#include <cerrno>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <map>
#include <new>
#include <vector>

#ifndef _WIN32
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "conv-region-internal.h"

using namespace cmi_region;

namespace {

// The area's header. The owner fills it before any target names the area,
// and stores magic last.
constexpr uint64_t kAreaMagic = 0x31415243494d43ull; // "CMICRA1"
struct AreaHeader {
  std::atomic<uint64_t> magic;
  uint32_t nRanks, lineBytes;
  uint32_t linesPerRank, slotsPerRank;
  uint32_t slotBytes, pad;
  uint64_t firedOffset;  // per rank, one cache line: the fired list's head
  uint64_t linesOffset;  // per rank, sliceBytes of lines
  uint64_t sliceBytes;
  uint64_t slotsOffset;  // per rank, slotsBytes of region slots
  uint64_t slotsBytes;
  uint64_t totalBytes;
};

size_t pageBytes() {
  return std::max<size_t>(CmiGetPageSize(), CMI_CACHE_LINE_SIZE);
}

size_t roundUp(size_t n, size_t to) { return (n + to - 1) / to * to; }

// The area's layout for this process: the same arithmetic in the owner and in
// every peer, since the header records it.
void layout(AreaHeader &h, uint32_t nRanks, uint32_t linesPerRank) {
  size_t page = pageBytes();
  h.nRanks = nRanks;
  h.lineBytes = (uint32_t)sizeof(CounterLine);
  h.linesPerRank = linesPerRank;
  h.slotsPerRank = kMaxRegionsPerPe;
  h.slotBytes = (uint32_t)sizeof(RegionSlot);
  h.pad = 0;
  h.firedOffset = roundUp(sizeof(AreaHeader), CMI_CACHE_LINE_SIZE);
  h.linesOffset =
      roundUp(h.firedOffset + (size_t)nRanks * CMI_CACHE_LINE_SIZE, page);
  h.sliceBytes = roundUp((size_t)linesPerRank * sizeof(CounterLine), page);
  h.slotsOffset = h.linesOffset + (size_t)nRanks * h.sliceBytes;
  h.slotsBytes = roundUp((size_t)kMaxRegionsPerPe * sizeof(RegionSlot), page);
  h.totalBytes = h.slotsOffset + (size_t)nRanks * h.slotsBytes;
}

bool g_verbose = false;
CmiNodeLock g_lock;
uint32_t g_pid = 0;
uint32_t g_linesPerRank = kMaxCountersPerPe;

// This process's area, once made; null before, and for good if it could not
// be made.
std::atomic<char *> g_area{nullptr};
size_t g_areaBytes = 0;
bool g_areaTried = false;
char g_areaName[32];

// The region arena (CmiRegionAlloc where the process has host peers): one
// object, /cmi<pid>r, of +region_arena_bytes of address space, which host
// peers map. Its header records the owner's address of the object, so that
// a peer finds a piece at pieceAddr - ownerBase in its own mapping. The free
// list is the owner's own memory, under g_lock: CmiRegionAlloc is a setup
// call.
constexpr uint64_t kArenaMagic = 0x31415241494d43ull; // "CMIARA1"
struct ArenaHeader {
  std::atomic<uint64_t> magic;
  uint64_t ownerBase; // the owner's address of the object's first byte
  uint64_t bytes;     // the whole object
  uint64_t dataOffset;
};
constexpr size_t kDefaultArenaBytes = (size_t)256 << 20;
size_t g_arenaLimit = kDefaultArenaBytes;
std::atomic<char *> g_arena{nullptr};
size_t g_arenaBytes = 0, g_arenaUsed = 0;
bool g_arenaTried = false, g_arenaFullNoticed = false;
char g_arenaName[32];
std::map<size_t, size_t> *g_arenaFree = nullptr; // offset to length

bool g_atExit = false;
bool g_xpmemNoticed = false;

// A host peer's counter area or region arena, as this process maps it;
// opened the first time this process attaches to a target that names it,
// and kept until exit.
struct PeerArea {
  bool tried = false;
  uint32_t pid = 0;
  char *base = nullptr;
  size_t bytes = 0;
  const AreaHeader *header() const {
    return reinterpret_cast<const AreaHeader *>(base);
  }
  const ArenaHeader *arena() const {
    return reinterpret_cast<const ArenaHeader *>(base);
  }
};
// by process, under g_lock
std::vector<PeerArea> *g_peerAreas = nullptr, *g_peerArenas = nullptr;

void areaName(char *out, size_t n, uint32_t pid, char kind) {
  snprintf(out, n, "/cmi%u%c", pid, kind);
}

void notice(const char *fmt, ...) {
  if (!g_verbose) return;
  char s[512];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(s, sizeof(s), fmt, ap);
  va_end(ap);
  CmiPrintf("Reconverse> regions: %s\n", s);
}

void atExit();

void registerAtExit() {
  if (g_atExit) return;
  g_atExit = true;
  atexit(atExit);
}

#ifndef _WIN32
// Creates and maps this process's object of the given name and size; null,
// with errno, if it cannot. A name left by an earlier process with this pid
// (an aborted run) is removed first: no live process can own it.
char *createObject(const char *name, size_t bytes) {
  int fd = shm_open(name, O_CREAT | O_EXCL | O_RDWR, 0600);
  if (fd < 0 && errno == EEXIST) {
    shm_unlink(name);
    fd = shm_open(name, O_CREAT | O_EXCL | O_RDWR, 0600);
  }
  if (fd < 0) return nullptr;
  // pages are allocated when first written, so the size is address space
  if (ftruncate(fd, (off_t)bytes) != 0) {
    int e = errno;
    close(fd);
    shm_unlink(name);
    errno = e;
    return nullptr;
  }
  void *p = mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  int e = errno;
  close(fd);
  if (p == MAP_FAILED) {
    shm_unlink(name);
    errno = e;
    return nullptr;
  }
  return static_cast<char *>(p);
}
#endif

// At exit: the owner removes its names, the way the IPC pool does
// (cmishm.cpp), and every mapping goes. An aborted run leaves its names
// behind, as it leaves the pool's segments.
void atExit() {
#ifndef _WIN32
  if (char *a = g_area.load(std::memory_order_acquire)) {
    munmap(a, g_areaBytes);
    shm_unlink(g_areaName);
  }
  if (char *a = g_arena.load(std::memory_order_acquire)) {
    munmap(a, g_arenaBytes);
    shm_unlink(g_arenaName);
  }
  for (std::vector<PeerArea> *v : {g_peerAreas, g_peerArenas})
    for (PeerArea &pa : *v)
      if (pa.base != nullptr) munmap(pa.base, pa.bytes);
#endif
}

#ifndef _WIN32
// Maps a host peer's object by name, for reading and writing, without
// creating it; null, with errno, if it cannot.
char *openObject(const char *name, size_t *bytes) {
  int fd = shm_open(name, O_RDWR, 0);
  if (fd < 0) return nullptr;
  struct stat st;
  if (fstat(fd, &st) != 0 || st.st_size <= 0) {
    int e = errno;
    close(fd);
    errno = e != 0 ? e : EINVAL;
    return nullptr;
  }
  void *p = mmap(nullptr, (size_t)st.st_size, PROT_READ | PROT_WRITE,
                 MAP_SHARED, fd, 0);
  int e = errno;
  close(fd);
  if (p == MAP_FAILED) {
    errno = e;
    return nullptr;
  }
  *bytes = (size_t)st.st_size;
  return static_cast<char *>(p);
}
#endif

// The area of process node, whose pid is pid, mapped on first use; null if
// it cannot be, with a notice the first time. Under g_lock.
PeerArea *peerArea(int node, uint32_t pid) {
  PeerArea &pa = (*g_peerAreas)[node];
  if (pa.tried) return pa.pid == pid && pa.base != nullptr ? &pa : nullptr;
  pa.tried = true;
  pa.pid = pid;
#ifdef _WIN32
  return nullptr;
#else
  char name[32];
  areaName(name, sizeof(name), pid, 'c');
  size_t bytes = 0;
  char *p = openObject(name, &bytes);
  if (p == nullptr) {
    notice("process %d's shared counter area %s could not be opened (%s); "
           "this process reaches its counters through the network", node,
           name, strerror(errno));
    return nullptr;
  }
  auto *h = reinterpret_cast<const AreaHeader *>(p);
  if (bytes < sizeof(AreaHeader) ||
      h->magic.load(std::memory_order_acquire) != kAreaMagic ||
      h->totalBytes != bytes || h->lineBytes != sizeof(CounterLine) ||
      h->slotBytes != sizeof(RegionSlot)) {
    munmap(p, bytes);
    notice("process %d's shared counter area %s is not one this build "
           "made; this process reaches its counters through the network",
           node, name);
    return nullptr;
  }
  pa.base = p;
  pa.bytes = bytes;
  registerAtExit();
  return &pa;
#endif
}

// The region arena of process node, mapped on first use, as peerArea maps
// its counter area. Under g_lock.
PeerArea *peerArena(int node, uint32_t pid) {
  PeerArea &pa = (*g_peerArenas)[node];
  if (pa.tried) return pa.pid == pid && pa.base != nullptr ? &pa : nullptr;
  pa.tried = true;
  pa.pid = pid;
#ifdef _WIN32
  return nullptr;
#else
  char name[32];
  areaName(name, sizeof(name), pid, 'r');
  size_t bytes = 0;
  char *p = openObject(name, &bytes);
  if (p == nullptr) {
    notice("process %d's region arena %s could not be opened (%s); this "
           "process reaches its regions through the network", node, name,
           strerror(errno));
    return nullptr;
  }
  auto *h = reinterpret_cast<const ArenaHeader *>(p);
  if (bytes < sizeof(ArenaHeader) ||
      h->magic.load(std::memory_order_acquire) != kArenaMagic ||
      h->bytes != bytes) {
    munmap(p, bytes);
    notice("process %d's region arena %s is not one this build made; this "
           "process reaches its regions through the network", node, name);
    return nullptr;
  }
  pa.base = p;
  pa.bytes = bytes;
  registerAtExit();
  return &pa;
#endif
}

CounterLine *peerLineOf(const PeerArea &pa, int rank, uint32_t index) {
  const AreaHeader *h = pa.header();
  if (rank < 0 || (uint32_t)rank >= h->nRanks || index >= h->linesPerRank)
    return nullptr;
  return reinterpret_cast<CounterLine *>(pa.base + h->linesOffset +
                                         (size_t)rank * h->sliceBytes +
                                         (size_t)index * h->lineBytes);
}

std::atomic<uint32_t> *peerFiredOf(const PeerArea &pa, int rank) {
  return reinterpret_cast<std::atomic<uint32_t> *>(
      pa.base + pa.header()->firedOffset + (size_t)rank * CMI_CACHE_LINE_SIZE);
}

RegionSlot *peerSlotOf(const PeerArea &pa, int rank, uint32_t slot) {
  const AreaHeader *h = pa.header();
  if (rank < 0 || (uint32_t)rank >= h->nRanks || slot >= h->slotsPerRank)
    return nullptr;
  return reinterpret_cast<RegionSlot *>(pa.base + h->slotsOffset +
                                        (size_t)rank * h->slotsBytes +
                                        (size_t)slot * h->slotBytes);
}

} // namespace

std::atomic<char *> CmiRegionFiredHeads{nullptr};

namespace cmi_region {

void shmNodeInit(char **argv, uint32_t linesPerRank, bool verbose) {
  g_lock = CmiCreateLock();
  g_peerAreas = new std::vector<PeerArea>(CmiNumNodes());
  g_peerArenas = new std::vector<PeerArea>(CmiNumNodes());
  g_arenaFree = new std::map<size_t, size_t>();
  CmiInt8 arena = (CmiInt8)kDefaultArenaBytes;
  if (CmiGetArgLongDesc(argv, "+region_arena_bytes", &arena,
                        "address space of the shared arena CmiRegionAlloc "
                        "takes regions from where the process has host peers "
                        "(+ipc); 0 for none")) {
    if (arena < 0)
      CmiAbort("+region_arena_bytes %lld: give a size in bytes, or 0 for no "
               "arena\n", (long long)arena);
  }
  g_arenaLimit = (size_t)arena;
  g_verbose = verbose;
  g_linesPerRank = linesPerRank;
#ifndef _WIN32
  g_pid = (uint32_t)getpid();
#endif
}

uint32_t processId() { return g_pid; }

size_t arenaLimit() { return g_arenaLimit; }

void *arenaAlloc(size_t bytes) {
#ifdef _WIN32
  (void)bytes;
  return nullptr;
#else
  if (g_arenaLimit == 0 || !hostPeers()) return nullptr;
  size_t page = pageBytes();
  size_t need = roundUp(bytes, page);
  void *out = nullptr;
  CmiLock(g_lock);
  if (!g_arenaTried) {
    g_arenaTried = true;
    areaName(g_arenaName, sizeof(g_arenaName), g_pid, 'r');
    size_t total = page + roundUp(g_arenaLimit, page);
    char *a = createObject(g_arenaName, total);
    if (a == nullptr) {
      notice("the region arena %s (%zu bytes of address space, "
             "+region_arena_bytes) could not be made (%s); CmiRegionAlloc "
             "uses ordinary memory, which host peers reach through the "
             "network", g_arenaName, total, strerror(errno));
    } else {
      auto *h = new (a) ArenaHeader();
      h->ownerBase = (uint64_t)(uintptr_t)a;
      h->bytes = total;
      h->dataOffset = page;
      h->magic.store(kArenaMagic, std::memory_order_release);
      g_arenaBytes = total;
      (*g_arenaFree)[page] = total - page;
      registerAtExit();
      g_arena.store(a, std::memory_order_release);
    }
  }
  if (char *a = g_arena.load(std::memory_order_relaxed)) {
    // first fit
    for (auto it = g_arenaFree->begin(); it != g_arenaFree->end(); ++it) {
      if (it->second < need) continue;
      size_t off = it->first, len = it->second;
      g_arenaFree->erase(it);
      if (len > need) (*g_arenaFree)[off + need] = len - need;
      g_arenaUsed += need;
      out = a + off;
      break;
    }
    if (out == nullptr && !g_arenaFullNoticed) {
      g_arenaFullNoticed = true;
      notice("a CmiRegionAlloc of %zu bytes does not fit in the region arena "
             "(%zu of %zu bytes in use, +region_arena_bytes); such regions "
             "are ordinary memory, which host peers reach through the "
             "network", bytes, g_arenaUsed, g_arenaBytes - page);
    }
  }
  CmiUnlock(g_lock);
  return out;
#endif
}

// Memory goes back once the region's destroy has completed; its pages stay
// allocated in the object, for the next allocation there.
void arenaFree(void *p, size_t bytes) {
  char *a = g_arena.load(std::memory_order_acquire);
  size_t len = roundUp(bytes, pageBytes());
  size_t off = (size_t)((char *)p - a);
  CmiLock(g_lock);
  g_arenaUsed -= len;
  auto next = g_arenaFree->lower_bound(off);
  if (next != g_arenaFree->end() && off + len == next->first) {
    len += next->second;
    next = g_arenaFree->erase(next);
  }
  if (next != g_arenaFree->begin()) {
    auto prev = std::prev(next);
    if (prev->first + prev->second == off) {
      prev->second += len;
      CmiUnlock(g_lock);
      return;
    }
  }
  (*g_arenaFree)[off] = len;
  CmiUnlock(g_lock);
}

bool hostPeers() { return CmiIpcEnabled() && CmiIpcNumPeers() > 1; }

bool ensureCounterArea() {
  if (g_area.load(std::memory_order_acquire) != nullptr) return true;
#ifdef _WIN32
  return false;
#else
  if (!hostPeers()) return false;
  CmiLock(g_lock);
  if (!g_areaTried) {
    g_areaTried = true;
    AreaHeader h;
    layout(h, (uint32_t)CmiMyNodeSize(), g_linesPerRank);
    areaName(g_areaName, sizeof(g_areaName), g_pid, 'c');
    char *a = createObject(g_areaName, h.totalBytes);
    if (a == nullptr) {
      notice("the shared counter area %s (%zu bytes of address space) could "
             "not be made (%s); host peers reach this process's counters "
             "through the network", g_areaName, (size_t)h.totalBytes,
             strerror(errno));
    } else {
      auto *hdr = new (a) AreaHeader();
      hdr->nRanks = h.nRanks;
      hdr->lineBytes = h.lineBytes;
      hdr->linesPerRank = h.linesPerRank;
      hdr->slotsPerRank = h.slotsPerRank;
      hdr->slotBytes = h.slotBytes;
      hdr->firedOffset = h.firedOffset;
      hdr->linesOffset = h.linesOffset;
      hdr->sliceBytes = h.sliceBytes;
      hdr->slotsOffset = h.slotsOffset;
      hdr->slotsBytes = h.slotsBytes;
      hdr->totalBytes = h.totalBytes;
      // the fired lists' heads are 0, empty, as the pages start
      hdr->magic.store(kAreaMagic, std::memory_order_release);
      g_areaBytes = h.totalBytes;
      registerAtExit();
      g_area.store(a, std::memory_order_release);
      CmiRegionFiredHeads.store(a + h.firedOffset, std::memory_order_release);
    }
  }
  CmiUnlock(g_lock);
  return g_area.load(std::memory_order_acquire) != nullptr;
#endif
}

CounterLine *areaLines(int rank, uint32_t chunk) {
  char *a = g_area.load(std::memory_order_acquire);
  if (a == nullptr) return nullptr;
  auto *h = reinterpret_cast<AreaHeader *>(a);
  size_t off = (size_t)chunk * pageBytes();
  if (rank < 0 || (uint32_t)rank >= h->nRanks || off >= h->sliceBytes)
    return nullptr;
  return reinterpret_cast<CounterLine *>(a + h->linesOffset +
                                         (size_t)rank * h->sliceBytes + off);
}

RegionSlot *areaSlots(int rank, uint32_t chunk) {
  char *a = g_area.load(std::memory_order_acquire);
  if (a == nullptr) return nullptr;
  auto *h = reinterpret_cast<AreaHeader *>(a);
  size_t off = (size_t)chunk * pageBytes();
  if (rank < 0 || (uint32_t)rank >= h->nRanks || off >= h->slotsBytes)
    return nullptr;
  return reinterpret_cast<RegionSlot *>(a + h->slotsOffset +
                                        (size_t)rank * h->slotsBytes + off);
}

bool inCounterArea(const void *p) {
  const char *a = g_area.load(std::memory_order_acquire);
  return a != nullptr && (const char *)p >= a && (const char *)p < a + g_areaBytes;
}

} // namespace cmi_region

namespace cmi_region {

std::atomic<uint32_t> *firedHeadOf(int rank) {
  char *heads = CmiRegionFiredHeads.load(std::memory_order_acquire);
  return heads == nullptr ? nullptr
                          : reinterpret_cast<std::atomic<uint32_t> *>(
                                heads + (size_t)rank * CMI_CACHE_LINE_SIZE);
}

void attachSameHost(CmiAttachmentRec *a) {
  a->peerLine = nullptr;
  a->peerFired = nullptr;
  a->peerSlot = nullptr;
  a->peerPiece = nullptr;
  a->xpmem = nullptr;
  a->peerData = kDataNetwork;
  const CmiTarget &t = a->target;
  if (t.ownerNode == CmiMyNode() || t.ownerPid == 0 ||
      !CmiIpcReaches(t.ownerNode))
    return;
  int rank = CmiRankOf(t.ownerPe);
  CmiLock(g_lock);
  if (t.flags & kTargetCountShared) {
    if (PeerArea *pa = peerArea(t.ownerNode, t.ownerPid)) {
      if (t.flags & kTargetHasCounter) {
        a->peerLine = peerLineOf(*pa, rank, t.counterIndex);
        if (a->peerLine != nullptr) a->peerFired = peerFiredOf(*pa, rank);
      }
      if (t.flags & kTargetHasRegion)
        a->peerSlot = peerSlotOf(*pa, rank, t.regionSlot);
    }
  }
  if (t.flags & kTargetInArena) {
    if (PeerArea *pa = peerArena(t.ownerNode, t.ownerPid)) {
      uint64_t owner = pa->arena()->ownerBase;
      if (t.pieceAddr >= owner && t.pieceAddr - owner <= pa->bytes &&
          t.pieceBytes <= pa->bytes - (t.pieceAddr - owner)) {
        a->peerPiece = pa->base + (t.pieceAddr - owner);
        a->peerData = kDataArena;
      }
    }
  } else if (a->peerSlot != nullptr && CmiIpcUsesXpmem()) {
    // user memory, in xpmem mode: this handle's own attachment of the
    // piece's pages of the owner's address space, which the pool's xpmem
    // segment exports whole (design 6); only where the region's slot is
    // mapped too, since a copy checks its generation first
    void *att = nullptr;
    char *p = static_cast<char *>(CmiIpcXpmemAttach(
        t.ownerNode, (uintptr_t)t.pieceAddr, t.pieceBytes, &att));
    if (p != nullptr) {
      a->peerPiece = p;
      a->xpmem = att;
      a->peerData = kDataXpmem;
    } else if (!g_xpmemNoticed) {
      g_xpmemNoticed = true;
      notice("xpmem could not attach %llu bytes of process %d's memory (%s); "
             "this process reaches such regions through the network",
             (unsigned long long)t.pieceBytes, t.ownerNode, strerror(errno));
    }
  }
  CmiUnlock(g_lock);
}

void releaseSameHost(CmiAttachmentRec *a) {
  if (a->xpmem == nullptr) return;
  CmiIpcXpmemDetach(a->xpmem);
  a->xpmem = nullptr;
  a->peerPiece = nullptr;
}

} // namespace cmi_region
