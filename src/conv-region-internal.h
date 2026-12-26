// Regions, counters and attachments: what conv-region.cpp and
// conv-region-attach.cpp share. See doc/internals/persistent-family.md.

#ifndef CONV_REGION_INTERNAL_H
#define CONV_REGION_INTERNAL_H

#include <atomic>
#include <cstdint>
#include <deque>
#include <unordered_map>
#include <vector>

#include "converse_internal.h"
#include "conv-region.h"

// Design 11's checks that cost something on every contribution. Set by the
// RECONVERSE_ERROR_CHECKING CMake option.
#ifndef CMI_REGION_CHECKS
#define CMI_REGION_CHECKS 0
#endif

struct CmiAttachRec;

namespace cmi_region {

// One CmiDetachTargets call's done callback (conv-region-attach.cpp).
struct DetachWait;

// A PE's counters, and its regions, are numbered below this, the 16-bit
// signal's range.
constexpr uint32_t kMaxCountersPerPe = 65536;
constexpr uint32_t kMaxRegionsPerPe = 65536;

// CmiTarget::flags
enum TargetFlags : uint16_t {
  kTargetHasRegion = 1,
  kTargetHasCounter = 2,
  kTargetQdCounted = 4, // the counter has an action, so QD counts its rounds
  kTargetHasRkey = 8,   // the region is registered with the network
  // the counter's line and the region's slot (its landed count and
  // generation), whichever the target has, are in the owner process's
  // shared counter area, which its host peers map (design 5.1)
  kTargetCountShared = 16,
  kTargetInArena = 32, // the region is in the owner process's region arena
  kTargetHasDevHandle = 64, // devHandle and devOffset name the allocation
};

// CmiTarget::sigKind: what a put with signal's 16-bit signal names.
enum SignalKind : uint16_t {
  kSignalCounter = 0, // a counter of the owner PE: decrement it
  kSignalRegion = 1,  // a region of the owner PE, for a put without a counter
};

enum LineFlags : uint32_t {
  kLineLive = 1,        // a counter owns the line
  kLineCheckRounds = 2, // CMI_COUNTER_CHECK_ROUNDS
  kLineHasAction = 4,   // the counter has an action (a host peer cannot read
                        // fireMsg, a pointer of the owner's process)
};

// One counter. Everything a contributing thread reads or writes is on this
// line and nothing else is, so that the line can sit in the shared counter
// area, where host peers in other processes write it through their own
// mappings (design 5.1, 5.2).
struct alignas(CMI_CACHE_LINE_SIZE) CounterLine {
  std::atomic<int32_t> word;         // contributions still expected this round
  std::atomic<uint32_t> generation;  // incremented when a destroy completes
  std::atomic<uint32_t> armedRounds; // rounds armed so far (round check)
  std::atomic<uint32_t> flags;       // LineFlags
  int32_t ownerRank; // set when the chunk is allocated, never changed
  uint32_t index;    // likewise
  // the counter's message, in the owner's process; null for no action. Only
  // the owner's process reads it.
  std::atomic<void *> fireMsg;
  // the next line on the owner PE's fired list, as index + 1; 0 ends it
  std::atomic<uint32_t> firedNext;
  // The GPUDirect flush (doc/internals/persistent-family.md): devMask holds
  // a bit per device of the device regions in targets naming this counter
  // (devBit), set by the owner PE; devPending the bits of the network
  // writes that have arrived and not been flushed. Both 0 for a new counter.
  std::atomic<uint32_t> devMask;
  std::atomic<uint32_t> devPending;
};
// A device's bit in devMask and devPending; bit 31 means every device.
inline uint32_t devBit(int dev) {
  return dev >= 0 && dev < 31 ? 1u << dev : 1u << 31;
}
// address-free, so that two mappings of one page work (design 5.2)
static_assert(std::atomic<int32_t>::is_always_lock_free,
              "the counter word must be lock-free");
static_assert(std::atomic<uint32_t>::is_always_lock_free &&
                  std::atomic<uint64_t>::is_always_lock_free,
              "the shared area's atomics must be lock-free");
static_assert(sizeof(CounterLine) == CMI_CACHE_LINE_SIZE,
              "one counter per cache line");

// What threads other than the owner read of a region slot: the puts without
// a counter that have landed in it, and its generation (the live region's,
// or the next region's once the destroy has completed), which an in-process
// put or get checks against its target's. Where the process has the shared
// counter area, the slots are there too, for host peers (design 5.1).
// flush holds kSlotDevice for a device region where the device table has
// flushRemoteWrites, set by the owner PE at CmiRegionCreate, and kSlotFlushPending once a network put without a
// counter has written the region since the owner PE last flushed its device
// for it (regionSignalHandler; CmiRegionLandedUncounted clears it).
struct RegionSlot {
  std::atomic<uint64_t> landed;
  std::atomic<uint32_t> generation;
  std::atomic<uint32_t> flush;
};
constexpr uint32_t kSlotDevice = 1, kSlotFlushPending = 2;
static_assert(sizeof(RegionSlot) == 16, "a region slot is 16 bytes");

// A PE's counters, in chunks of a page of lines, allocated by the owner PE
// on first use and never freed. A lookup goes through the chunk table; where
// the process has the shared counter area, the chunks are pages of the area
// at fixed places (conv-region-shm.cpp).
struct CounterSlice {
  std::atomic<CounterLine *> *chunks; // kMaxCountersPerPe / linesPerChunk
  // the region slots, in chunks of the same kind
  std::atomic<RegionSlot *> *slotChunks;
};

// The message that runs a counter's action on the owner PE (design 5.3).
struct FireMsg {
  char core[CmiMsgHeaderSizeBytes];
  int32_t rank;
  uint32_t index;
  uint32_t generation;
};

enum class ObjState : int { Live, Destroying };

// How a host peer reaches a target's piece (CmiAttachmentRec::peerData):
// kDataDeviceIpc through this process's IPC mapping of the owner's device
// allocation (IpcMapping).
enum PeerData : uint8_t {
  kDataNetwork = 0,
  kDataArena = 1,
  kDataXpmem = 2,
  kDataDeviceIpc = 3
};

// This process's mapping of a host peer's device allocation
// (conv-region-device.cpp), shared by the registrations that reach it.
struct IpcMapping;

// Attach-protocol message: registrations or detach notices for objects of
// one owner process, from one origin process (design 10.1). A notice says
// how many contributions the process made, per counter (design 10.2).
enum class AttachOp : uint8_t { Register = 1, Notice = 2 };
enum class ObjKind : uint8_t { Region = 1, Counter = 2 };
struct AttachEntry {
  int32_t ownerPe;
  uint32_t slot; // region slot or counter index
  uint32_t gen;
  uint8_t kind;  // ObjKind
  uint8_t pad[3];
  uint32_t firstCount, nCounts; // this entry's CountEntries in the message
  // a notice's reply token: the origin process's address of the detach
  // callbacks waiting for it, sent back once the owner has applied (or
  // dropped) the notice; 0 for none, and in every registration
  uint64_t replyToken;
};
// Contributions through one registration: to a counter, or (counterIndex
// kUncounted) puts without a counter into the region.
constexpr uint32_t kUncounted = 0xffffffffu;
struct CountEntry {
  uint32_t counterIndex, counterGen;
  uint64_t count;
};
struct AttachMsg {
  char core[CmiMsgHeaderSizeBytes];
  int32_t fromNode;
  int32_t n, nCounts;
  uint8_t op; // AttachOp
  uint8_t pad[3];
  // n AttachEntries, then nCounts CountEntries
};
inline AttachEntry *attachEntries(AttachMsg *m) {
  return reinterpret_cast<AttachEntry *>(m + 1);
}
inline CountEntry *countEntries(AttachMsg *m) {
  return reinterpret_cast<CountEntry *>(attachEntries(m) + m->n);
}

// Owner to origin process: detach from this object (10.1, 10.2).
struct DetachRequestMsg {
  char core[CmiMsgHeaderSizeBytes];
  int32_t ownerNode;
  AttachEntry entry;
};

// Owner to origin process: a notice that carried a reply token was applied,
// or dropped (its object's generation was destroyed).
struct DetachReplyMsg {
  char core[CmiMsgHeaderSizeBytes];
  uint64_t token;
};

struct DoneMsg {
  char core[CmiMsgHeaderSizeBytes];
  CmiDoneFn fn;
  void *arg;
};

// A device put or get in a PE's batch (conv-region-device.cpp): what its
// completion checks, decrements and ends. The handle's target holds the
// generations checked; the handle is not reused while the copy is in flight.
struct DeviceCopy {
  CounterLine *line;  // the target's counter, for a put that has one
  CmiCounter local;   // or null
  CmiAttachmentRec *handle;
  CmiAttachRec *rec;
  bool put;           // CmiPut, else CmiGet
  // the piece is a host peer's, reached through shared memory: line is the
  // handle's peerLine, and the region's slot its peerSlot
  bool peer;
  uint8_t kind; // DeviceCopyKind
  // other kinds: the transfer's context (conv-region.cpp), which
  // deviceEntryDone uses; handle and rec are null for the owner's entries
  void *net;
  void (*notify)(void *); // kNotify: run with net (CmiDeviceCopyNotify)
};
// What a batch entry's completion does: count a copy that has completed,
// or issue a network transfer that waited for the stream (design 8.2 (c)).
// Staged transfers (deviceEntryDone): kStagedPut, the origin's copy into a
// pinned buffer, then the put message; kStagedGet, the reader's wait for the
// stream, then the get request; kStagedArrival, the owner's copy of a put
// message into its device region; kStagedReply, the owner's copy out of its
// device region, then the reply; kStagedGetDone, the reader's copy of the
// reply into device memory. kNotify: a copy of the layer above
// (CmiDeviceCopyNotify), whose function runs.
enum DeviceCopyKind : uint8_t {
  kDeviceCopy = 0,
  kNetPut,
  kNetGet,
  kStagedPut,
  kStagedGet,
  kStagedArrival,
  kStagedReply,
  kStagedGetDone,
  kNotify
};

// Per-PE state, touched only by its PE.
struct PeState {
  int rank;
  // counters, by index
  std::vector<CmiCounterRec *> counters;
  std::deque<uint32_t> freeCounters; // least recently freed first
  uint32_t nextCounter = 0;
  // each index's message, made for the first counter with an action there
  // and kept for every later one: never freed, so a late push (an
  // erroneous program) cannot reach freed memory
  std::vector<FireMsg *> messages;
  // an index whose destroyed counter's message is still queued; its
  // handler returns the index to freeCounters
  std::vector<uint8_t> withheld;
  // regions, by slot
  std::vector<CmiRegionRec *> regions;
  std::vector<uint32_t> regionGen; // outlives the records
  std::deque<uint32_t> freeRegions;
#if CMI_REGION_CHECKS
  // +region_test_take_delay: when this PE first found its fired list not
  // empty and left it untaken; below 0 when it is not holding one
  double takeHeldSince = -1;
#endif
};

PeState *peState();
CounterLine *lineOf(int rank, uint32_t index); // null if never allocated
// a region slot of a PE of this process; null if never allocated
RegionSlot *regionSlotOf(int rank, uint32_t slot);

// Converse handler indices, the same on every PE.
int attachHandlerIdx();
int detachRequestHandlerIdx();

// Queues a message that runs fn(arg) on this PE (postDone) or on PE rank of
// this process (postDoneOn), from the scheduler; nothing if fn is NULL.
void postDone(CmiDoneFn fn, void *arg);
void postDoneOn(int rank, CmiDoneFn fn, void *arg);
void qdCount(int created, int processed);
// A contribution of weight k within the owner's process (contribute in
// conv-region.cpp); checked: count-checked as a target's counter.
void contributeHere(CounterLine *L, int32_t k, const char *call, bool checked);

// conv-region-device.cpp. The installed device operations, or null.
const CmiDeviceOps *deviceOps();
// Aborts unless device operations are installed.
const CmiDeviceOps *needDeviceOps(const char *call);
// Issues the copy on stream (aborts if it fails) and adds c to this PE's
// batch on stream and the stream's device, counted as created for QD (the
// batch's completion processes it); a batch on another stream or device,
// and one of 256, gets its completion recorded. Returns the stream's device.
int deviceIssue(void *dst, const void *src, size_t bytes, void *stream,
                const DeviceCopy &c);
// conv-region.cpp: an entry of a kind other than kDeviceCopy, whose stream's
// work has completed: issues a network transfer, sends a staged transfer's
// message, ends a staged transfer's copy, or runs a kNotify entry's function.
void deviceEntryDone(const DeviceCopy &c);
// How device puts and gets from this process to t's device region in
// another process travel where they do not take the IPC path, both the
// same way: through the network (a put with signal, a one-sided get) where
// it has put with signal; staged through host memory where it has not (or
// no one-sided transfers); or not at all. *why, if not null, receives the
// reason they do not take the network (kViaStaged, kViaNone), else null.
enum DeviceVia : uint8_t { kViaNone, kViaNetwork, kViaStaged };
DeviceVia deviceVia(const CmiTarget &t, const char **why = nullptr);
// A pinned buffer of at least n bytes (allocPinned), from the process's
// pool; aborts if none can be allocated. stagingRelease gives it back, from
// any PE of the process, with the same n.
void *stagingAcquire(size_t n, const char *call);
void stagingRelease(void *p, size_t n);
// conv-region.cpp: a device copy's region and counter at its completion,
// checked against the target's generations in every build; peerSlot is the
// region's slot in a host peer's area for a peer copy, else null.
void checkLiveAtCompletion(const CmiTarget &t, CounterLine *L,
                           const RegionSlot *peerSlot, const char *call);
// A host peer's contribution of weight k through its mapping of the owner's
// area (contributePeer in conv-region.cpp).
void contributePeerK(CounterLine *L, int32_t k, std::atomic<uint32_t> *fired,
                     const CmiTarget &t, const char *call);
// The IPC mapping of the allocation t's device region lies in, opened on
// the calling PE's current device or found open, its reference count
// raised; null, with *why set, if the open fails. A failed open is not
// remembered: the next call tries again. Under the attach table lock, as is
// ipcRelease.
IpcMapping *ipcAcquire(const CmiTarget &t, const char **why);
// Lowers m's reference count; the last release closes it.
void ipcRelease(IpcMapping *m);
// The mapped base of m.
char *ipcMapped(const IpcMapping *m);
// A network registration of a device allocation (conv-region-device.cpp).
struct SourceReg;
// For a device put's source or a device get's destination [p, p + bytes),
// bytes > 0, through the network; the installed operations have
// allocationBase and allocationId (deviceVia). *reg receives the
// registration of the allocation holding it, made on a miss, its in-flight
// count raised, and *mr its mr. Where there is none (allocationId or
// allocationBase fails, or the range runs past the allocation): host
// memory gets *reg null and *mr MR_NULL (the backend registers it for the
// transfer); device memory returns false, with one notice per process.
// The registration is made on the network device of the target whose rkey
// is given; where the network refuses it (now, or earlier while the entry
// was cached): true, *reg null, *mr MR_NULL and *refused true (the caller
// stages), with one notice per process. Aborts if an entry of a freed
// allocation still has transfers in flight. On the calling PE, never inside
// a network completion.
bool sourceAcquire(const void *p, size_t bytes, const char *call,
                   const void *rkey, SourceReg **reg, comm_backend::mr_t *mr,
                   bool *refused);
// True the first time for once, and every time under +region_verbose: the
// rule of the regions' notices.
bool noticeDue(std::atomic<bool> &once);
// Lowers its in-flight count; any thread. Null is allowed.
void sourceRelease(SourceReg *e);
// +region_device_ipc and +region_device_reg_cache
void deviceNodeInit(char **argv);
bool deviceIpcOn();
#if CMI_REGION_CHECKS
// +region_test_completion_delay: spin in operationDone, for tests
void testCompletionDelay();
// +region_test_registration_delay (milliseconds; 0: off) and
// +region_test_notice_first, for tests
int testRegistrationDelayMs();
bool testNoticeFirst();
#endif

// Owner side of the attach protocol (conv-region.cpp): a registration or
// notice, with its counts, for one of this PE's objects; false if the
// object's generation is gone.
bool applyAttach(AttachOp op, const AttachEntry &e, const CountEntry *counts,
                 int fromNode);
void sendDetachRequest(int toNode, const AttachEntry &e);
// Owner side: answers a notice's reply token (conv-region-attach.cpp).
void sendDetachReply(int toNode, uint64_t token);

// Init, called from conv-region-attach.cpp's module init.
void attachNodeInit();
void attachPeInit();

// conv-region-shm.cpp: memory shared with the processes on this host
// (design 5.1, 6).
void shmNodeInit(char **argv, uint32_t linesPerRank, bool verbose);
size_t arenaLimit(); // +region_arena_bytes
uint32_t processId(); // names this process's shared objects
// whether this process shares memory with other processes on its host (+ipc)
bool hostPeers();
// This process's shared counter area, made on first use where it has host
// peers; false where it has none or the area could not be made.
bool ensureCounterArea();
// The area's page for one chunk of a rank's lines, or of its region slots,
// its memory reserved (on Linux, where a full /dev/shm would otherwise be a
// SIGBUS at the first touch); null without the area, or if the page could
// not be reserved. The owner PE calls these once per chunk.
CounterLine *areaLines(int rank, uint32_t chunk);
RegionSlot *areaSlots(int rank, uint32_t chunk);
bool inCounterArea(const void *p);
// This process's region arena (CmiRegionAlloc where it has host peers):
// page-aligned memory for bytes, reserved, or null if there is no arena, it
// does not fit, or its memory could not be reserved (/dev/shm full);
// arenaFree returns it.
void *arenaAlloc(size_t bytes);
void arenaFree(void *p, size_t bytes);
// p's offset in this process's region arena; false if p is not in it
bool arenaOffset(const void *p, uint64_t *off);
// [off, off + bytes) of process node's region arena (pid is its pid) through
// this process's mapping of it, mapped on first use; null if it cannot be
// mapped or the range is not in its data (the mock's IPC open)
char *peerArenaAt(int node, uint32_t pid, uint64_t off, uint64_t bytes);
// The head of a rank's fired list in this process's area (design 5.3): the
// index + 1 of the line a host peer pushed last, 0 when empty.
std::atomic<uint32_t> *firedHeadOf(int rank);
// At attach, in a host peer of the target's owner: where this process
// reaches the target's counter (and, from the arena or xpmem, its piece)
// through its mappings; each stays null where the network is used.
void attachSameHost(CmiAttachmentRec *a);
// Detaches a handle's xpmem attachment; it keeps peerData, so that a put or
// get through it aborts rather than use the network. Under the table lock.
void releaseSameHost(CmiAttachmentRec *a);

// A transfer to another process through a registration has completed
// locally (origin side), or, for one a message carries, has been sent; the
// last one of a registration whose notice waits sends it.
void operationDone(CmiAttachRec *rec);

// Aborts unless a is a live attachment: names the call, and says whether a
// was detached already.
void checkAttachment(const CmiAttachmentRec *a, const char *call);

} // namespace cmi_region

using cmi_region::CounterLine;
using cmi_region::ObjState;

struct CmiRegionRec {
  struct Piece {
    size_t offset, bytes;
  };
  void *base;
  size_t bytes;
  CmiMemKind kind;
  int devId;
  bool runtimeAllocated;
  bool inArena; // from the region arena (CmiRegionAlloc with host peers)
  int32_t ownerPe;
  uint32_t slot, generation;
  std::vector<Piece> pieces;
  std::unordered_map<int, int> balance; // process: registrations - notices
  std::vector<CmiCounterRec *> pairedCounters;
  comm_backend::mr_t mr; // MR_NULL when not registered
  uint8_t rkey[CMI_TARGET_RKEY_BYTES];
  uint64_t expectedUncounted; // puts without a counter, from the notices
  // A device region's IPC handle, made at its first CmiTargetMake where host
  // peers may use it: devHandleState 0 not tried, 1 made, -1 none
  // (the operations cannot export the memory)
  int8_t devHandleState;
  uint8_t devHandle[CMI_TARGET_DEVHANDLE_BYTES];
  uint64_t devOffset; // base minus the allocation's base
  uint64_t devKey;
  ObjState state;
  int destroyFlags;
  bool recheck; // a timer will check the destroy again
  CmiDoneFn done;
  void *doneArg;
};

struct CmiCounterRec {
  CounterLine *line;
  int32_t ownerPe;
  uint32_t index, generation;
  CmiCounterAction action;
  int flags;
  // named in a CmiTargetMake: CmiCounterContribute count-checks it as a
  // target's counter; otherwise it is a local counter, whose early
  // completions count toward its next round
  bool inTarget;
  int32_t curN;                       // N of the armed round
  uint32_t roundsStarted, roundsArmed;
  // N summed over the rounds armed and over those whose action started; the
  // contributions that have reached the word are sumArmed - word
  uint64_t sumArmed, sumStarted;
  // of those, the ones that had reached the word before CmiCounterCreateFrom
  // made this counter; CmiCounterLanded and the destroy leave them out, QD
  // still counts them (0 for a counter from CmiCounterCreate)
  int64_t landedBase;
  std::vector<CmiRegionRec *> pairedRegions;
  std::unordered_map<int, int> balance; // counter-only attachments
  // contributions reported by the notices and made by the owner itself
  // (CmiCounterContribute); a destroy waits until landedOf() reaches it
  uint64_t expected;
  ObjState state;
  int destroyFlags;
  bool recheck; // a timer will check the destroy again
  CmiDoneFn done;
  void *doneArg;
};

// CmiCounterState::flags: the counter's CmiCounterCreate flags, and these
// bits of the runtime's, which CmiCounterCreateFrom checks against what it
// is given and restores.
constexpr int kStateHasAction = 1 << 30; // the counter had an action
constexpr int kStateInTarget = 1 << 29;  // it was named in a CmiTargetMake

// An origin process's registration with one region (or counter) of one
// generation, shared by its attachments (design 3.1, 10.1). Fields other
// than the atomics are under the table lock.
enum class AttachState : int { Registered, DetachedByOwner };
struct CmiAttachRec {
  int32_t ownerNode;
  cmi_region::AttachEntry entry;
  int refs;
  bool inTable;
  bool noticeSent;
  std::atomic<int> state; // AttachState
  // transfers to another process issued and not yet locally complete (one
  // that a message carries: until just after its send; a host peer's copy
  // or decrement through shared memory, an xpmem attachment's included:
  // while it is under way), plus kNoticePending once the notice waits for
  // them to reach zero
  std::atomic<uint64_t> outstanding;
  // the PE that sends the notice that waited, and the message that tells it
  // to: set before kNoticePending, and read only by the completion that sees
  // kNoticePending | 1 (operationDone)
  int noticeRank;
  void *noticeMsg;
  std::vector<CmiAttachmentRec *> handles;
  // contributions of detached handles: (counter index, generation) or
  // kUncounted, to count
  std::unordered_map<uint64_t, uint64_t> retired;
  // detach callbacks that wait for this registration's notice, until the
  // notice is built; they then move into its reply token
  std::vector<cmi_region::DetachWait *> waits;
  // a device region of a host peer: the IPC mapping its handles copy
  // through, released when the notice is built; ipcTried once the first
  // handle has decided, and ipcWhy the reason a failed decision gave
  cmi_region::IpcMapping *ipc;
  bool ipcTried;
  const char *ipcWhy;
};
constexpr uint64_t kNoticePending = 1ull << 63;

// CmiAttachmentRec::magic of a detached handle; a live one's is
// CMI_TARGET_MAGIC.
constexpr uint32_t kAttachmentDetached = 0x44544443u; // "CDTD"
// Detached handles wait in a FIFO and are reused only once more than this
// many wait, so that a use after detach is caught until that many later
// detaches have passed.
constexpr size_t kDetachedHandlesKept = 4096;

// One CmiAttachTarget's handle; a cache line of its own (or more), since
// handles are recycled across PEs and written on every contribution.
struct alignas(CMI_CACHE_LINE_SIZE) CmiAttachmentRec {
  std::atomic<uint32_t> magic; // read by any PE that is handed the handle
  CmiTarget target;
  CmiAttachRec *rec;
  // contributions through this handle; also the round check's k
  std::atomic<uint64_t> contributions;
  // transfers through this handle issued and not yet locally complete: a
  // put with signal until its local completion, a get from another process
  // until its data is in place (CmiAttachmentInFlight). Raised before the
  // issue, lowered with release after the completion's other work; a
  // detached handle is reused only once it is 0.
  std::atomic<int32_t> inFlight;
  // A host peer's view of the target (design 5.2 (b), 6), set at attach;
  // null where this process uses the network. In the owner's shared
  // counter area: the counter's line and the owner PE's fired list, and the
  // region's slot (its generation, and, for a target with no counter, its
  // landed count).
  CounterLine *peerLine;
  std::atomic<uint32_t> *peerFired;
  cmi_region::RegionSlot *peerSlot;
  // the piece's first byte through this process's mapping of the owner's
  // region arena (peerData kDataArena) or through this handle's own xpmem
  // attachment of the piece's pages (kDataXpmem, `xpmem`); null where the
  // network carries data, and once an xpmem attachment has been detached
  char *peerPiece;
  void *xpmem;
  uint8_t peerData; // cmi_region::PeerData
};

#endif // CONV_REGION_INTERNAL_H
