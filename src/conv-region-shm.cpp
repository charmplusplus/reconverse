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
  // the process that made it: a peer uses the area only if these are the
  // target's (areaName)
  uint32_t ownerPid;
  int32_t ownerNode;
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

// Whether n pieces of each bytes, from off, end by limit.
bool fits(uint64_t off, uint64_t n, uint64_t each, uint64_t limit) {
  return off <= limit && (n == 0 || each <= (limit - off) / n);
}

// Whether a peer's area header describes a layout inside the object: the
// peer computes every line, fired-list head and slot from these fields, and
// a bad offset would make it write outside the object (or into the wrong
// part of it). The same build makes the same layout, so this costs nothing
// and catches only a corrupt or foreign object.
bool layoutOk(const AreaHeader *h) {
  return h->nRanks >= 1 && h->firedOffset >= sizeof(AreaHeader) &&
         fits(h->firedOffset, h->nRanks, CMI_CACHE_LINE_SIZE,
              h->linesOffset) &&
         (uint64_t)h->linesPerRank * h->lineBytes <= h->sliceBytes &&
         fits(h->linesOffset, h->nRanks, h->sliceBytes, h->slotsOffset) &&
         (uint64_t)h->slotsPerRank * h->slotBytes <= h->slotsBytes &&
         fits(h->slotsOffset, h->nRanks, h->slotsBytes, h->totalBytes);
}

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
// The objects' descriptors, kept open on Linux for reserve(); -1 elsewhere.
int g_areaFd = -1, g_arenaFd = -1;

// The region arena (CmiRegionAlloc where the process has host peers): one
// object, /cmi<pid>n<node>r, of +region_arena_bytes of address space, which
// host peers map. Its header records the owner's address of the object, so that
// a peer finds a piece at pieceAddr - ownerBase in its own mapping. The free
// list is the owner's own memory, under g_lock: CmiRegionAlloc is a setup
// call.
constexpr uint64_t kArenaMagic = 0x31415241494d43ull; // "CMIARA1"
struct ArenaHeader {
  std::atomic<uint64_t> magic;
  uint32_t ownerPid; // the process that made it, as in AreaHeader
  int32_t ownerNode;
  uint64_t ownerBase; // the owner's address of the object's first byte
  uint64_t bytes;     // the whole object
  uint64_t dataOffset;
};
constexpr size_t kDefaultArenaBytes = (size_t)256 << 20;
size_t g_arenaLimit = kDefaultArenaBytes;
std::atomic<char *> g_arena{nullptr};
size_t g_arenaBytes = 0, g_arenaUsed = 0;
bool g_arenaTried = false;
char g_arenaName[32];
std::map<size_t, size_t> *g_arenaFree = nullptr; // offset to length

// Puts [off, off + len) back on the arena's free list, merged with its
// neighbours. Under g_lock.
void arenaRelease(size_t off, size_t len) {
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
      return;
    }
  }
  (*g_arenaFree)[off] = len;
}

bool g_atExit = false;
std::atomic<bool> g_peerOwnerWarned{false}, g_peerOpenWarned{false};
std::atomic<bool> g_peerHeaderWarned{false}, g_arenaFullWarned{false};
std::atomic<bool> g_xpmemWarned{false};
std::atomic<bool> g_areaWarned{false}, g_areaPageWarned{false};
std::atomic<bool> g_arenaWarned{false}, g_arenaReserveWarned{false};
std::atomic<bool> g_deviceWarned{false};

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

// The names of process `node`'s objects, whose pid is pid: /cmi<pid>n<node>c
// (the counter area) and /cmi<pid>n<node>r (the region arena). The node
// number is in the name, as in the IPC pool's segments (cmishm.cpp), because
// the processes of one job can run in separate PID namespaces that share
// /dev/shm (per-rank containers on one IPC namespace), where two of them can
// have the same pid; the header records the pid and node too, and a peer
// checks them. Two jobs that share /dev/shm and whose processes have the
// same pid and node number still collide, as the pool's segments do (the
// later one replaces the name, createObject). macOS limits a name to 31
// characters (PSHMNAMLEN); this one has at most 26 (two 10-digit numbers),
// and the length is checked. False, with errno, if the name does not fit.
constexpr size_t kShmNameMax = 31;
bool areaName(char *out, size_t n, uint32_t pid, int node, char kind) {
  int len = snprintf(out, n, "/cmi%un%d%c", pid, node, kind);
  if (len < 0 || (size_t)len >= n || (size_t)len > kShmNameMax) {
    out[0] = 0;
    errno = ENAMETOOLONG;
    return false;
  }
  return true;
}

// A notice that the program runs on a slower path than it asked for, or
// that something failed: printed in every build the first time for its
// flag, and every time under +region_verbose.
void warn(std::atomic<bool> &once, const char *fmt, ...) {
  if (once.exchange(true) && !g_verbose) return;
  char s[512];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(s, sizeof(s), fmt, ap);
  va_end(ap);
  CmiError("Reconverse> regions: %s\n", s);
}

void atExit();

void registerAtExit() {
  if (g_atExit) return;
  g_atExit = true;
  atexit(atExit);
}

// Reserves the memory of [off, off + bytes) of one of this process's
// objects; 0, or the error (ENOSPC when /dev/shm is full). On Linux the
// object is a file in tmpfs, which ftruncate only sizes: a page is allocated
// when first touched, and if /dev/shm is full then (a container's default
// 64 MiB, say) the touch is a SIGBUS, with no message. posix_fallocate
// allocates the pages now, or fails, so that the caller can fall back
// instead. Elsewhere it does nothing: on macOS a POSIX shared-memory object
// is anonymous memory, not a file of a size-limited file system, so a touch
// does not fail for want of space, and posix_fallocate does not exist
// there.
int reserve(int fd, size_t off, size_t bytes) {
#if defined(__linux__)
  int e;
  do {
    e = posix_fallocate(fd, (off_t)off, (off_t)bytes);
  } while (e == EINTR);
  return e;
#else
  (void)fd;
  (void)off;
  (void)bytes;
  return 0;
#endif
}

#ifndef _WIN32
// Creates and maps this process's object of the given name and size, and
// reserves its first `head` bytes, which the caller writes at once; null,
// with errno, if it cannot. *fd receives the descriptor on Linux, for later
// reservations, and -1 elsewhere, where it is closed. A name left by an
// earlier process with this pid and node number (an aborted run) is removed
// first: no live process of this job can own it.
char *createObject(const char *name, size_t bytes, size_t head, int *fd) {
  *fd = -1;
  if (name[0] == 0) return nullptr; // areaName failed, errno set
  int f = shm_open(name, O_CREAT | O_EXCL | O_RDWR, 0600);
  if (f < 0 && errno == EEXIST) {
    shm_unlink(name);
    f = shm_open(name, O_CREAT | O_EXCL | O_RDWR, 0600);
  }
  if (f < 0) return nullptr;
  // pages are allocated when first written (or reserved), so the size is
  // address space
  int e = ftruncate(f, (off_t)bytes) != 0 ? errno : reserve(f, 0, head);
  void *p = MAP_FAILED;
  if (e == 0) {
    p = mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, f, 0);
    if (p == MAP_FAILED) e = errno;
  }
  if (e != 0) {
    close(f);
    shm_unlink(name);
    errno = e;
    return nullptr;
  }
#if defined(__linux__)
  *fd = f;
#else
  close(f);
#endif
  return static_cast<char *>(p);
}
#endif

// At exit: the owner removes its names, the way the IPC pool does
// (cmishm.cpp). An aborted run leaves its names behind, as it leaves the
// pool's segments. Nothing is unmapped: the kernel unmaps at exit, and
// exit() called from one PE while others still run (a user's exit(), not
// ConverseExit, which parks the other ranks first) would leave them
// faulting in a mapping removed under them, in CmiSchedulerPollIpc or in a
// contribution through a peer's mapping, and the exit status would be a
// crash. The fired lists' heads, which every scheduler loop reads, are
// cleared first, so that the schedulers stop taking from them; a loop that
// loaded the pointer just before still finds the mapping.
void atExit() {
  CmiRegionFiredHeads.store(nullptr, std::memory_order_release);
#ifndef _WIN32
  if (g_area.load(std::memory_order_acquire) != nullptr)
    shm_unlink(g_areaName);
  if (g_arena.load(std::memory_order_acquire) != nullptr)
    shm_unlink(g_arenaName);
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
  size_t bytes = 0;
  char *p = areaName(name, sizeof(name), pid, node, 'c')
                ? openObject(name, &bytes)
                : nullptr;
  if (p == nullptr) {
    warn(g_peerOpenWarned,
         "process %d's shared counter area %s could not be opened (%s); "
         "this process reaches its counters through the network for the "
         "rest of the run", node, name, strerror(errno));
    return nullptr;
  }
  auto *h = reinterpret_cast<const AreaHeader *>(p);
  if (bytes < sizeof(AreaHeader) ||
      h->magic.load(std::memory_order_acquire) != kAreaMagic ||
      h->totalBytes != bytes || h->lineBytes != sizeof(CounterLine) ||
      h->slotBytes != sizeof(RegionSlot) || !layoutOk(h)) {
    munmap(p, bytes);
    warn(g_peerHeaderWarned,
         "process %d's shared counter area %s is not one this build made; "
         "this process reaches its counters through the network", node,
         name);
    return nullptr;
  }
  if (h->ownerPid != pid || h->ownerNode != node) {
    uint32_t ownerPid = h->ownerPid;
    int ownerNode = h->ownerNode;
    munmap(p, bytes);
    warn(g_peerOwnerWarned,
         "the shared memory object %s was made by process %d (pid %u), not "
         "by process %d (pid %u), which the target names; this process "
         "reaches process %d's counters and regions through the network",
         name, ownerNode, ownerPid, node, pid, node);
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
  size_t bytes = 0;
  char *p = areaName(name, sizeof(name), pid, node, 'r')
                ? openObject(name, &bytes)
                : nullptr;
  if (p == nullptr) {
    warn(g_peerOpenWarned,
         "process %d's region arena %s could not be opened (%s); this "
         "process reaches its regions through the network for the rest of "
         "the run", node, name, strerror(errno));
    return nullptr;
  }
  auto *h = reinterpret_cast<const ArenaHeader *>(p);
  if (bytes < sizeof(ArenaHeader) ||
      h->magic.load(std::memory_order_acquire) != kArenaMagic ||
      h->bytes != bytes || h->dataOffset < sizeof(ArenaHeader) ||
      h->dataOffset > bytes) {
    munmap(p, bytes);
    warn(g_peerHeaderWarned,
         "process %d's region arena %s is not one this build made; this "
         "process reaches its regions through the network", node, name);
    return nullptr;
  }
  if (h->ownerPid != pid || h->ownerNode != node) {
    uint32_t ownerPid = h->ownerPid;
    int ownerNode = h->ownerNode;
    munmap(p, bytes);
    warn(g_peerOwnerWarned,
         "the shared memory object %s was made by process %d (pid %u), not "
         "by process %d (pid %u), which the target names; this process "
         "reaches process %d's counters and regions through the network",
         name, ownerNode, ownerPid, node, pid, node);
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
    areaName(g_arenaName, sizeof(g_arenaName), g_pid, CmiMyNode(), 'r');
    size_t total = page + roundUp(g_arenaLimit, page);
    // the header page is reserved now; each allocation reserves its own
    // range when it is handed out (reserve), since reserving the whole
    // arena here would take +region_arena_bytes of /dev/shm from every
    // process with +ipc, whether or not it calls CmiRegionAlloc
    char *a = createObject(g_arenaName, total, page, &g_arenaFd);
    if (a == nullptr) {
      warn(g_arenaWarned,
           "the region arena %s (%zu bytes of address space, "
           "+region_arena_bytes) could not be made (%s); CmiRegionAlloc "
           "uses ordinary memory, which host peers reach through the "
           "network", g_arenaName, total, strerror(errno));
    } else {
      auto *h = new (a) ArenaHeader();
      h->ownerPid = g_pid;
      h->ownerNode = CmiMyNode();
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
    size_t off = 0;
    bool found = false;
    for (auto it = g_arenaFree->begin(); it != g_arenaFree->end(); ++it) {
      if (it->second < need) continue;
      off = it->first;
      size_t len = it->second;
      g_arenaFree->erase(it);
      if (len > need) (*g_arenaFree)[off + need] = len - need;
      g_arenaUsed += need;
      found = true;
      break;
    }
    if (!found) {
      // a large drop in speed for host peers' puts into such a region
      warn(g_arenaFullWarned,
           "a CmiRegionAlloc of %zu bytes does not fit in the region arena "
           "(%zu of %zu bytes in use, +region_arena_bytes); such regions are "
           "ordinary memory, which host peers reach through the network",
           bytes, g_arenaUsed, g_arenaBytes - page);
    } else if (int e = reserve(g_arenaFd, off, need)) {
      // the range's memory, so that a full /dev/shm gives ordinary memory
      // here rather than a SIGBUS at the first touch; a range freed before
      // keeps its pages, and reserving it again costs nothing
      arenaRelease(off, need);
      warn(g_arenaReserveWarned,
           "the memory of a CmiRegionAlloc of %zu bytes could not be "
           "reserved in the region arena %s (%s; is /dev/shm full?); such "
           "regions are ordinary memory, which host peers reach through the "
           "network", bytes, g_arenaName, strerror(e));
    } else {
      out = a + off;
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
  arenaRelease(off, len);
  CmiUnlock(g_lock);
}

bool arenaOffset(const void *p, uint64_t *off) {
  const char *a = g_arena.load(std::memory_order_acquire);
  if (a == nullptr || (const char *)p < a || (const char *)p >= a + g_arenaBytes)
    return false;
  *off = (uint64_t)((const char *)p - a);
  return true;
}

char *peerArenaAt(int node, uint32_t pid, uint64_t off, uint64_t bytes) {
  if (node < 0 || node >= CmiNumNodes()) return nullptr;
  char *p = nullptr;
  CmiLock(g_lock);
  if (PeerArea *pa = peerArena(node, pid)) {
    if (off >= pa->arena()->dataOffset && off <= pa->bytes &&
        bytes <= pa->bytes - off)
      p = pa->base + off;
  }
  CmiUnlock(g_lock);
  return p;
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
    areaName(g_areaName, sizeof(g_areaName), g_pid, CmiMyNode(), 'c');
    // the header and the fired lists' heads, which the scheduler reads, are
    // reserved now; each chunk page when the owner PE takes it (areaChunk)
    char *a = createObject(g_areaName, h.totalBytes, h.linesOffset, &g_areaFd);
    if (a == nullptr) {
      warn(g_areaWarned,
           "the shared counter area %s (%zu bytes of address space) could "
           "not be made (%s); host peers reach this process's counters "
           "through the network", g_areaName, (size_t)h.totalBytes,
           strerror(errno));
    } else {
      auto *hdr = new (a) AreaHeader();
      hdr->ownerPid = g_pid;
      hdr->ownerNode = CmiMyNode();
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

} // namespace cmi_region

namespace {

// A rank's chunk page of lines (or of region slots) in the area, its memory
// reserved; null without the area, or if the page could not be reserved
// (reserve), and the chunk is then private memory, which host peers reach
// through the network. The owner PE calls this once per chunk.
char *areaChunk(int rank, uint32_t chunk, bool lines) {
  char *a = g_area.load(std::memory_order_acquire);
  if (a == nullptr) return nullptr;
  auto *h = reinterpret_cast<AreaHeader *>(a);
  size_t page = pageBytes();
  size_t off = (size_t)chunk * page;
  size_t each = lines ? h->sliceBytes : h->slotsBytes;
  if (rank < 0 || (uint32_t)rank >= h->nRanks || off >= each) return nullptr;
  off += (lines ? h->linesOffset : h->slotsOffset) + (size_t)rank * each;
  if (int e = reserve(g_areaFd, off, page)) {
    warn(g_areaPageWarned,
         "a page of the shared counter area %s could not be reserved (%s; "
         "is /dev/shm full?); the %s of PE %d in it are private memory, and "
         "host peers reach them through the network", g_areaName,
         strerror(e), lines ? "counters" : "region slots",
         CmiNodeFirst(CmiMyNode()) + rank);
    return nullptr;
  }
  return a + off;
}

} // namespace

namespace cmi_region {

CounterLine *areaLines(int rank, uint32_t chunk) {
  return reinterpret_cast<CounterLine *>(areaChunk(rank, chunk, true));
}

RegionSlot *areaSlots(int rank, uint32_t chunk) {
  return reinterpret_cast<RegionSlot *>(areaChunk(rank, chunk, false));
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

} // namespace cmi_region

namespace {

// A device target of another process that this attachment cannot reach
// through an IPC mapping: its device puts and gets go through the network,
// are staged through host memory, or return CMI_REGION_EUNSUPPORTED
// (deviceVia), puts and gets judged separately. One notice per process.
void deviceFallback(const CmiTarget &t, const char *why) {
  const char *pw = nullptr;
  DeviceVia p = deviceVia(t, true, &pw), g = deviceVia(t, false);
  if (p == kViaNetwork)
    warn(g_deviceWarned,
         "device puts and gets from process %d to a device region of process "
         "%d go through the network: %s", CmiMyNode(), t.ownerNode, why);
  else if (g == kViaNetwork)
    warn(g_deviceWarned,
         "device gets from process %d to a device region of process %d go "
         "through the network, and device puts %s (%s): %s", CmiMyNode(),
         t.ownerNode,
         p == kViaStaged ? "are staged through host memory"
                         : "return CMI_REGION_EUNSUPPORTED",
         pw, why);
  else if (p == kViaStaged && g == kViaStaged)
    warn(g_deviceWarned,
         "device puts and gets from process %d to a device region of process "
         "%d are staged through host memory (%s): %s", CmiMyNode(),
         t.ownerNode, pw, why);
  else
    warn(g_deviceWarned,
         "device puts and gets from process %d to a device region of process "
         "%d return CMI_REGION_EUNSUPPORTED: %s, and the network path is "
         "missing: %s",
         CmiMyNode(), t.ownerNode, why, pw);
}

// Whether the target's owner runs on this host; true where the topology is
// not known.
bool ownerOnThisHost(const CmiTarget &t) {
  return !CmiCpuTopologyEnabled() ||
         CmiPeOnSamePhysicalNode(CmiMyPe(), t.ownerPe);
}

// Whether the owner's device is one this process sees; true where the
// target or the operations cannot say.
bool deviceVisible(const CmiDeviceOps *ops, uint64_t key) {
  if (key == 0 || ops->deviceKey == nullptr || ops->numDevices == nullptr)
    return true;
  int n = ops->numDevices();
  for (int d = 0; d < n; d++)
    if (ops->deviceKey(d) == key) return true;
  return false;
}

// The first handle of a registration decides for all of them: the IPC
// mapping of the owner's allocation, or null with the reason.
IpcMapping *openDevice(const CmiTarget &t, const char **why) {
  const CmiDeviceOps *ops = deviceOps();
  if (!(t.flags & kTargetHasDevHandle)) {
    *why = "the owner's device operations could not export an IPC handle of "
           "the region's memory";
  } else if (ops == nullptr) {
    *why = "this process has no device operations (CmiRegionSetDeviceOps)";
  } else if (ops->ipcOpen == nullptr || ops->ipcClose == nullptr) {
    *why = "this process's device operations have no IPC open";
  } else if (!deviceVisible(ops, t.devKey)) {
    *why = "the owner's device is not visible to this process; launch so "
           "that each process sees every GPU of the node (check "
           "CUDA_VISIBLE_DEVICES or ROCR_VISIBLE_DEVICES in each task)";
  } else {
    return ipcAcquire(t, why);
  }
  return nullptr;
}

// A device region of a host peer: the piece through the registration's IPC
// mapping, where the region's slot and the counter's line, if any, are in
// the owner's area (the copy's completion decrements through them).
void attachDevice(CmiAttachmentRec *a) {
  const CmiTarget &t = a->target;
  CmiAttachRec *rec = a->rec;
  if (!deviceIpcOn()) {
    deviceFallback(t, "+region_device_ipc off");
    return;
  }
  if (a->peerSlot == nullptr ||
      ((t.flags & kTargetHasCounter) && a->peerLine == nullptr)) {
    deviceFallback(t, "the region's slot or the counter is not in the "
                      "owner's shared counter area");
    return;
  }
  if (!rec->ipcTried) {
    rec->ipcTried = true;
    rec->ipc = openDevice(t, &rec->ipcWhy);
  }
  if (rec->ipc == nullptr) {
    deviceFallback(t, rec->ipcWhy);
    return;
  }
  a->peerPiece = ipcMapped(rec->ipc) + t.devOffset + t.pieceDisp;
  a->peerData = kDataDeviceIpc;
}

} // namespace

namespace cmi_region {

void attachSameHost(CmiAttachmentRec *a) {
  a->peerLine = nullptr;
  a->peerFired = nullptr;
  a->peerSlot = nullptr;
  a->peerPiece = nullptr;
  a->xpmem = nullptr;
  a->peerData = kDataNetwork;
  const CmiTarget &t = a->target;
  if (t.ownerNode == CmiMyNode()) return;
  bool device = t.memKind == CMI_MEM_DEVICE && (t.flags & kTargetHasRegion);
  if (t.ownerPid == 0 || !CmiIpcReaches(t.ownerNode)) {
    // another host: the network is the device path, with no notice
    if (device && !(deviceVia(t, true) == kViaNetwork && !ownerOnThisHost(t)))
      deviceFallback(t, CmiIpcEnabled()
                            ? "the owner is on another host, or runs "
                              "without +ipc"
                            : "this process runs without +ipc, which the "
                              "same-host device path needs");
    return;
  }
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
      // the piece lies in the arena's data, past its header page
      uint64_t owner = pa->arena()->ownerBase;
      uint64_t data = pa->arena()->dataOffset;
      if (t.pieceAddr >= owner && t.pieceAddr - owner >= data &&
          t.pieceAddr - owner <= pa->bytes &&
          t.pieceBytes <= pa->bytes - (t.pieceAddr - owner)) {
        a->peerPiece = pa->base + (t.pieceAddr - owner);
        a->peerData = kDataArena;
      }
    }
  } else if (a->peerSlot != nullptr && CmiIpcUsesXpmem() &&
             t.memKind == CMI_MEM_HOST) {
    // user host memory, in xpmem mode: this handle's own attachment of the
    // piece's pages of the owner's address space, which the pool's xpmem
    // segment exports whole (design 6); only where the region's slot is
    // mapped too, since a copy checks its generation first
    void *att = nullptr;
    // errno is set only if xpmem_attach refused; null with errno 0 means
    // the pool holds no access id for the owner (no segment id from it)
    errno = 0;
    char *p = static_cast<char *>(CmiIpcXpmemAttach(
        t.ownerNode, (uintptr_t)t.pieceAddr, t.pieceBytes, &att));
    int e = errno;
    if (p != nullptr) {
      a->peerPiece = p;
      a->xpmem = att;
      a->peerData = kDataXpmem;
    } else {
      warn(g_xpmemWarned,
           "xpmem could not attach %llu bytes of process %d's memory (%s); "
           "this process reaches such regions through the network",
           (unsigned long long)t.pieceBytes, t.ownerNode,
           e != 0 ? strerror(e)
                  : "the IPC pool holds no xpmem access id for that process");
    }
  }
  CmiUnlock(g_lock);
  if (device) attachDevice(a);
}

void releaseSameHost(CmiAttachmentRec *a) {
  if (a->xpmem == nullptr) return;
  CmiIpcXpmemDetach(a->xpmem);
  a->xpmem = nullptr;
  a->peerPiece = nullptr;
}

} // namespace cmi_region
