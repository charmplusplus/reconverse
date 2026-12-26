/*****************************************************************************
  Regions, counters and targets: the Converse layer of the persistent family

  An owner PE registers memory once (a region, optionally divided into
  pieces) and an atomic count with an action (a counter). It gives each origin
  a target: one piece of a region paired with one counter. An origin attaches
  to the target, and each CmiPut through it writes into the piece and
  decrements the counter; the contribution that takes the counter to zero
  queues the counter's action on the owner PE. The owner re-arms the counter
  for the next round.

  * Contiguous memory only: layouts (strided pieces) and variable-size
    pieces are refused.
  * Device memory (CMI_MEM_DEVICE) and streams, through device operations
    the layer above installs (CmiRegionSetDeviceOps, below): within the
    owner's process, from a host peer through a CUDA or HIP IPC mapping of
    the owner's allocation (with +ipc), and from any other process through
    the network (GPUDirect), or, where the network has no one-sided
    transfers (+nordma, LCW) or no put with signal, staged through
    host memory in the put and get messages. Where neither exists (device
    operations without the network members where the network has the
    transfer), a device put or get to another process without the IPC path
    returns CMI_REGION_EUNSUPPORTED.
  * Origins on the owner's PE, on other PEs of its process, and in other
    processes. With +ipc, a process on the owner's host decrements the
    counter through shared memory, and copies into a region from
    CmiRegionAlloc directly (into user memory too in +ipcmode xpmem);
    otherwise it, and a process on another host, uses the network.

  The owner's calls (create, add a piece, make a target, re-arm, destroy) run
  on the owner PE; an origin's calls run on any PE. Readiness is the
  application's: an origin puts into a piece only when the program's logic
  says the owner no longer needs its previous contents. A put is not a
  message: it lands whenever it arrives, whatever the owner is doing.

  Checks. Every build aborts on a put, get or signal through a detached
  attachment, through one the owner ended with CMI_DESTROY_DETACH_ALL, or
  through a target whose region or counter was destroyed; on a re-arm
  before the round's action has started; and on an owner's call made on
  another PE. A transfer to another process through an attachment the
  owner ended either aborts or is waited for, never neither, through shared
  memory as well; one that names a destroyed counter or region is caught
  where it lands, in most cases but not all, or, from a host peer through
  shared memory, by a check before the copy, which a destroy that completes
  during the call can miss. Within the owner's process these are checks
  made before the copy: a destroy that completes during the call is not
  caught, so origins there must have stopped before the owner destroys.
  Builds with error checking (the CMake option RECONVERSE_ERROR_CHECKING, on
  by default where CMK_OPTIMIZE is 0) also abort on a contribution that
  arrives after its round fired and before the re-arm, and, for
  CMI_COUNTER_CHECK_ROUNDS counters, on one counted in place of another
  round's. Such an abort means the program's readiness
  logic is wrong there; a message send is the safe choice.

  A round, with one piece per origin and one counter (nOrigins, consume,
  lastRound, startNextStep and sendTarget stand for the application's):

    // owner PE
    static CmiRegion reg;
    static CmiCounter ctr;
    static void onRound(void *arg, CmiCounter c) {
      consume(arg);                   // the last read of this round's data
      if (lastRound()) {
        // every origin's last put has landed; origins detach on their own
        CmiRegionDestroy(reg, 0, NULL, NULL);  // memory freed when complete
        CmiCounterDestroy(ctr, 0, NULL, NULL);
      } else {
        // re-arm after the last read of this round, and before this PE
        // sends anything that lets an origin put the next round
        CmiCounterRearm(c, nOrigins);
        startNextStep();
      }
    }
    void ownerSetup(size_t bytes) {
      void *mem = CmiRegionAlloc(nOrigins * bytes, CMI_MEM_HOST, 0, 0, &reg);
      ctr = CmiCounterCreate(nOrigins, CmiCounterActionFn(onRound, mem), 0);
      for (int o = 0; o < nOrigins; o++) {
        int piece = CmiRegionAddPiece(reg, o * bytes, bytes, NULL, 0);
        CmiTarget t = CmiTargetMake(reg, piece, ctr);
        sendTarget(o, &t);            // plain data, copied into a message
      }
    }

    // origin, on any PE, once its target has arrived
    CmiAttachment a = CmiAttachTarget(&t);
    // each round, when the program's logic says the owner has finished
    // with the previous one; srcFree is a counter of this PE whose action
    // runs once src may be overwritten
    if (CmiPut(a, 0, src, bytes, NULL, srcFree, NULL) != CMI_REGION_OK)
      CmiAbort("CmiPut failed\n");
    // after the last round's put, and its srcFree action
    CmiDetachTarget(a, NULL, NULL);

  For puts without a counter, or a destroy before the last round fired,
  each origin instead detaches with a done callback and sends the owner a
  message from it; the owner destroys once it has every origin's message
  (CmiRegionDestroy, CmiDetachTarget).

  doc/internals/persistent-family.md describes the implementation; the
  design is charm's doc/persistent-family-design.md (section 4.9 has the
  readiness patterns).
 *****************************************************************************/

#ifndef CONV_REGION_H
#define CONV_REGION_H

#include <stddef.h>

#include "converse.h"

#ifdef __cplusplus
extern "C" {
#endif

/* CmiPut, CmiGet and CmiSignal return a value that must be checked: an
   error code means nothing was transferred or counted, and the owner would
   wait for that contribution forever. They are declared
   CMI_WARN_UNUSED_RESULT (converse.h). */

typedef enum { CMI_MEM_HOST = 0, CMI_MEM_DEVICE = 1 } CmiMemKind;

typedef struct CmiRegionRec *CmiRegion;
typedef struct CmiCounterRec *CmiCounter;
typedef struct CmiAttachmentRec *CmiAttachment;
/* A strided layout of a piece; not defined yet, so pass NULL. */
typedef struct CmiLayout CmiLayout;

/* A target of the whole region rather than of one piece. */
#define CMI_PIECE_ALL (-1)
/* CmiRegionAddPiece flags. A variable-size piece is not implemented yet. */
#define CMI_PIECE_VARSIZE 0x1
/* CmiCounterCreate flags.
   AUTO_REARM: the runtime re-arms the counter with the same N just before
   its action runs, and an explicit CmiCounterRearm of it aborts. Use it
   only when both hold (design 4.2): the action is the last use of the
   round's data (it copies or consumes the data before it returns), and no
   origin can issue the next round's put before the action has run. No
   check catches a violation: a put that lands after the automatic re-arm
   while the action still reads the data counts toward the next round.
   CHECK_ROUNDS: in an error-checking build, an origin's k-th contribution
   through one attachment aborts unless the owner has armed at least k
   rounds. Use it only when each attachment contributes once per round. The
   count starts at the attach: an origin that attaches after round r can run
   r rounds ahead undetected, and a handle attached again starts again from
   zero. Within a process, and from a host peer through shared memory, only. */
#define CMI_COUNTER_AUTO_REARM 0x1
#define CMI_COUNTER_CHECK_ROUNDS 0x2
/* CmiRegionDestroy/CmiCounterDestroy flags: ask every attached process to
   detach, rather than wait for each to call CmiDetachTarget. An origin's put,
   get or signal through an attachment the owner ended this way aborts; one
   to another process that was issued before the request arrived is waited
   for. Origins in the owner's process must have stopped before the
   destroy: a transfer of theirs under way when the request is handled is
   neither waited for nor caught. Like every destroy, it can wait only for
   processes whose registration has arrived; it does not lift
   CmiRegionDestroy's rule (see there). A done callback on an attachment the
   owner ended this way runs without waiting (CmiDetachTarget). */
#define CMI_DESTROY_DETACH_ALL 0x1

/* What CmiPut, CmiGet and CmiSignal return. */
#define CMI_REGION_OK 0
#define CMI_REGION_ECAPACITY (-1)    /* past the end of the target's piece */
#define CMI_REGION_ENOREGION (-2)    /* a put or get through a counter-only target */
#define CMI_REGION_ENOCOUNTER (-3)   /* a signal through a target with no counter */
#define CMI_REGION_EUNSUPPORTED (-4) /* a layout; a device put or get to
                                        another process with neither the
                                        IPC nor the network path, or from
                                        or into device memory whose
                                        allocation cannot be found */

/* A counter's action, run on the owner PE from the scheduler each time a
   round completes: a function, a Converse handler, or nothing (the owner
   reads CmiCounterValue). A handler receives a CmiCounterFiredMsg allocated
   for it, and frees it. */
typedef void (*CmiCounterFn)(void *arg, CmiCounter c);
typedef enum {
  CMI_ACTION_NONE = 0,
  CMI_ACTION_FN = 1,
  CMI_ACTION_HANDLER = 2
} CmiCounterActionKind;
typedef struct {
  CmiCounterActionKind kind;
  int handler;
  CmiCounterFn fn;
  void *arg;
} CmiCounterAction;
typedef struct {
  char core[CmiMsgHeaderSizeBytes];
  CmiCounter counter;
  uint32_t round; /* 1 for the counter's first round */
} CmiCounterFiredMsg;

static inline CmiCounterAction CmiCounterActionNone(void) {
  CmiCounterAction a;
  a.kind = CMI_ACTION_NONE;
  a.handler = -1;
  a.fn = NULL;
  a.arg = NULL;
  return a;
}
static inline CmiCounterAction CmiCounterActionFn(CmiCounterFn fn, void *arg) {
  CmiCounterAction a = CmiCounterActionNone();
  a.kind = CMI_ACTION_FN;
  a.fn = fn;
  a.arg = arg;
  return a;
}
static inline CmiCounterAction CmiCounterActionHandler(int handler) {
  CmiCounterAction a = CmiCounterActionNone();
  a.kind = CMI_ACTION_HANDLER;
  a.handler = handler;
  return a;
}

/* A completion callback, run from the scheduler: on the owner PE once a
   destroy has completed (CmiRegionDestroy, CmiCounterDestroy), or on the
   detaching PE once the owners have applied its detach notices
   (CmiDetachTarget). */
typedef void (*CmiDoneFn)(void *arg);

/* A target: plain data of a fixed size, 256 bytes, made by the owner and
   copied into any message. Its fields belong to the runtime. A target
   travels once per origin at setup (and, in Charm++, again when its owner
   migrates), so its size costs nothing per put. The device fields carry,
   for a device region, the CUDA or HIP IPC handle (64 bytes) of its
   allocation and the key of its device, for host peers; CmiTargetMake
   zeroes them otherwise, as it zeroes every field it does not set. */
#define CMI_TARGET_MAGIC 0x54524d43u /* "CMRT" */
#define CMI_TARGET_RKEY_BYTES 32
#define CMI_TARGET_LAYOUT_BYTES 64
#define CMI_TARGET_DEVHANDLE_BYTES 64
#define CMI_TARGET_RESERVED_BYTES 16
typedef struct CmiTarget {
  uint32_t magic;
  uint16_t flags;
  uint16_t memKind;
  int32_t ownerNode; /* the owner's process, as CmiMyNode() numbers it */
  int32_t ownerPe;   /* owner of the region and of the counter */
  uint32_t regionSlot, regionGen;
  uint32_t counterIndex, counterGen;
  uint16_t sigKind, sigValue; /* how a put with signal names the counter */
  uint32_t ownerPid; /* the owner process's id, which names its shared
                        memory on its host */
  uint64_t pieceAddr;  /* the owner's address of the piece's first byte */
  uint64_t pieceDisp;  /* the same, as an offset from the region's base */
  uint64_t pieceBytes; /* the piece's capacity */
  uint8_t rkey[CMI_TARGET_RKEY_BYTES];       /* the region's remote key */
  uint8_t layout[CMI_TARGET_LAYOUT_BYTES];   /* reserved for strided pieces */
  /* for a device region: the CUDA or HIP IPC handle of the region's
     allocation, where the device operations could export it; zero
     otherwise */
  uint8_t devHandle[CMI_TARGET_DEVHANDLE_BYTES];
  /* the region's base minus the base of the allocation that devHandle
     maps; zero without a handle */
  uint64_t devOffset;
  /* the key of the region's device (CmiDeviceOps deviceKey); zero for
     host memory and where unknown */
  uint64_t devKey;
  uint8_t reserved[CMI_TARGET_RESERVED_BYTES]; /* zero */
} CmiTarget;
/* The size and the places of the fields added after the first 160 bytes
   are part of the interface: targets travel between processes. */
#ifdef __cplusplus
static_assert(sizeof(CmiTarget) == 256, "CmiTarget is 256 bytes");
static_assert(offsetof(CmiTarget, devHandle) == 160 &&
                  offsetof(CmiTarget, devOffset) == 224 &&
                  offsetof(CmiTarget, devKey) == 232 &&
                  offsetof(CmiTarget, reserved) == 240,
              "CmiTarget's device fields follow its first 160 bytes");
#elif defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
_Static_assert(sizeof(CmiTarget) == 256, "CmiTarget is 256 bytes");
_Static_assert(offsetof(CmiTarget, devHandle) == 160 &&
                   offsetof(CmiTarget, devOffset) == 224 &&
                   offsetof(CmiTarget, devKey) == 232 &&
                   offsetof(CmiTarget, reserved) == 240,
               "CmiTarget's device fields follow its first 160 bytes");
#endif

/* Regions (owner PE). flags is 0. kind CMI_MEM_HOST takes devId 0;
   CMI_MEM_DEVICE takes the device the memory is on, as this process
   numbers its devices, and needs device operations (CmiRegionSetDeviceOps).
   CmiRegionCreate takes the program's memory; CmiRegionAlloc allocates it:
   host memory page-aligned from the process's shared region arena
   (+region_arena_bytes) where the process has host peers with +ipc, so
   that they copy into it directly, and from ordinary memory otherwise, or
   when the arena is full or (on Linux) /dev/shm cannot hold the region,
   with a notice; device memory with the operations' allocDevice.
   Where device operations are installed, every build checks the first and
   the last byte of the memory: it aborts on managed (unified) memory of
   either kind, on device memory given as CMI_MEM_HOST, and, for
   CMI_MEM_DEVICE, on memory that is not device memory or is on another
   device than devId. Device memory must be one allocation. */
CmiRegion CmiRegionCreate(void *base, size_t bytes, CmiMemKind kind, int devId,
                          int flags);
/* Allocates the memory too, and returns it; *out receives the region (out
   must not be NULL). */
void *CmiRegionAlloc(size_t bytes, CmiMemKind kind, int devId, int flags,
                     CmiRegion *out);
/* Returns the piece's number: 0, 1, ... in the order pieces are added.
   layout must be NULL and flags 0 for now. */
int CmiRegionAddPiece(CmiRegion r, size_t offset, size_t bytes,
                      const CmiLayout *layout, int flags);
/* For variable-size pieces, which are not implemented yet: always aborts. */
size_t CmiRegionPieceLength(CmiRegion r, int piece);
/* Completes once every attached process has detached and every contribution
   their detach notices report has landed; then done(arg) runs on this PE,
   and memory from CmiRegionAlloc is freed. Memory given to CmiRegionCreate
   may be freed once done has run. done may be NULL. For a device region
   registered with the network (several processes, one-sided transfers and
   put with signal),
   flushRemoteWrites runs for its device before done, so device work issued
   from done sees the network writes into it.
   When to call it, one of two points:
   (1) The action of a round that every origin's puts counted toward has
   started on the region's counter (for CMI_ACTION_NONE: CmiCounterValue
   has returned 0 or less), and no origin puts again: every contribution of
   that round has landed, whether or not its origin's registration has
   arrived. Firing is not enough: if the counter stays live, an action that
   has not started when the region is destroyed runs later and can read the
   region after its memory has been freed.
   (2) For puts without a counter, or a counter destroyed before its last
   round fired: each origin calls CmiDetachTarget with a done callback after
   its last put and sends the owner a message from the callback; the owner
   destroys once it has every origin's message. The callback runs once the
   owner has applied the origin's detach notice, so the destroy then waits
   for everything the origin reported. A message sent right after
   CmiDetachTarget without a callback ("I am done") is not enough in these
   cases: messages are not ordered, so it can overtake the origin's
   registration and notice, the destroy then completes without waiting for
   that origin, and its puts land in freed memory. A get reads the region
   until it completes: destroy only after every origin's gets have
   completed (their local counter has fired), not just been issued.
   If the region's counter also serves another region still in use, or a
   target with no region, call this only after the action of the last round
   that a put into this region counted toward has started (the
   shared-counter rule, design 10.2). A counter that is also passed as
   CmiPut's or CmiGet's `local` makes the destroy's wait inexact too: its
   local completions are not reported by notices, so they can make up for a
   put still in flight. */
void CmiRegionDestroy(CmiRegion r, int flags, CmiDoneFn done, void *arg);

/* Counters (owner PE). n is the first round's count of contributions. */
CmiCounter CmiCounterCreate(int32_t n, CmiCounterAction action, int flags);
/* Arms the next round with n contributions. Legal once the current round's
   action has started (for CMI_ACTION_NONE: once the value is at most 0);
   earlier, it aborts in every build. Re-arm where the owner has finished
   with the round's data (design 4.2): in the action after the last read, or
   later. A contribution of the next round that arrives before the re-arm
   (an early one) is counted correctly in production builds, and if n of
   them have arrived the round fires at once; but an error-checking build
   aborts on it, since it means the origin did not wait for readiness. With
   two buffers by parity (design 4.9, pattern 2), re-arm a round's counter
   before you send your own next round, or a correct put can arrive early.
   A local counter (CmiPut's or CmiGet's `local`) is not checked: its early
   completions count toward its next round in every build. */
void CmiCounterRearm(CmiCounter c, int32_t n);
/* Contributions still expected in the armed round; 0 or less once it is
   complete (an acquire load). Owner PE: every build aborts on another PE.
   For a counter with no action that network writes into device memory
   feed, the call that finds the round complete also flushes them (see
   "Device memory") before device work uses the data. */
int32_t CmiCounterValue(CmiCounter c);
/* Completes once every process attached to it has detached, every
   contribution their notices report has landed, and every region it was
   paired with in CmiTargetMake has been destroyed. Call it after the
   action of the last round that every origin's contributions counted
   toward has started (for CMI_ACTION_NONE: CmiCounterValue has returned 0
   or less), or, to destroy it before its last round fired, once every
   origin has sent its message from a CmiDetachTarget done callback (see
   CmiRegionDestroy: a destroy on a message sent without the callback can
   complete before an origin's registration arrives). Once it is called, no
   action of the counter runs: a round that has fired and whose action has
   not started is dropped. A counter passed as `local` to a CmiPut or
   CmiGet must not be destroyed until those transfers have completed: their
   completion decrements it. */
void CmiCounterDestroy(CmiCounter c, int flags, CmiDoneFn done, void *arg);

/* For a runtime that carries some contributions itself (Charm++ will send
   a put as a message while the region's owner migrates):

   CmiCounterContribute makes, on the owner PE of c, a contribution of
   weight k (k >= 1), as k contributions through targets would: it
   decrements the counter by k, and the one that completes the round queues
   the action, which runs later from the scheduler, never inside this call.
   Charm++ will use it at the owner, once it has copied a staged put's data
   into the region, and at an origin for the source completion of such a
   put on the origin's own local counter. Quiescence detection counts it as
   created(k) when it is made into a counter with an action, and processed
   with its round; into a counter with no action it is not counted, as a
   contribution within a process is not. The destroys of c and of the
   regions paired with it count it among the contributions they wait for,
   as they count those the notices report. It aborts in every build on
   another PE, on a counter whose destroy has been called, and for k < 1.
   An error-checking build count-checks it as it does a put through a
   target, if c has been named in a CmiTargetMake: it aborts if it arrives
   after the round fired and before the re-arm, or carries more than the
   round still expects. A counter never named in a target is taken for a
   local counter (CmiPut's `local`): its early contributions count toward
   its next round, unchecked. */
void CmiCounterContribute(CmiCounter c, int32_t k);
/* The contributions that have reached c's word since it was created, by
   any path: targets in this process, host peers, the network and
   CmiCounterContribute. Owner PE; an acquire load, so the data of every
   contribution it counts is in place; for network writes into device
   memory, the call runs flushRemoteWrites for their devices before it
   returns, so device work issued after it sees them (see "Device
   memory"). A runtime that knows how many
   contributions its origins made compares them with this count to learn
   that they have all landed, when no round's firing says so (Charm++ will,
   before a destroy or a migration). */
int64_t CmiCounterLanded(CmiCounter c);
/* The puts without a counter from other processes that have landed in r
   since it was created: through the network, or from a host peer through
   shared memory. A put without a counter made within r's process is not
   counted: a host put's data is in place when CmiPut returns, and a device
   put's at its completion, which only a detach notice waits for. Owner PE; an
   acquire load, as for CmiCounterLanded: for a device region, when network
   puts have landed since the previous flush, the call runs
   flushRemoteWrites for the region's device before it returns, so device
   work issued after it sees every put it counts. */
uint64_t CmiRegionLandedUncounted(CmiRegion r);

/* Migrating a counter to another PE, for a runtime that migrates the counter's
   owner (Charm++, design 10.3): CmiCounterMove ends the counter on its
   owner PE and writes its state, and CmiCounterCreateFrom makes, on the
   calling PE, a counter that continues from that state: the round in
   progress with the contributions it has received, early contributions of
   the next round, and the round numbers. The state is plain data, copied
   into any message between the processes of one program. Its fields
   belong to the runtime: word, the contributions still expected in the
   armed round (0 or less once it is complete, less than 0 with early
   contributions of the next); curN, the armed round's N; roundsArmed and
   roundsStarted, the rounds armed and those whose action has started;
   flags, the counter's CmiCounterCreate flags and bits of the runtime's. */
typedef struct {
  int32_t word, curN;
  uint32_t roundsArmed, roundsStarted;
  int flags;
} CmiCounterState;
/* 1 when a round of c has fired and its action has not started: the
   counter's message is queued, or about to be. 0 otherwise, and always for
   a counter with no action. Owner PE. */
int CmiCounterActionPending(CmiCounter c);
/* Ends c on its owner PE and writes its state to *out. c is invalid
   afterwards, and its index is free for another counter, with a new
   generation. Every build aborts on another PE, on a counter whose destroy
   has been called, while a region it was paired with in CmiTargetMake has
   not been destroyed (call CmiRegionDestroy first: a put into the region
   would decrement this counter), and while CmiCounterActionPending(c) is 1
   (call it once the round's action has started, in the action or later).
   It runs flushRemoteWrites for the devices of the network writes into
   device regions that reached c since its last firing, so device work
   issued after it sees them. It waits for nothing:
   * Every contribution to c must have landed before the call; Charm++
     compares CmiCounterLanded with the contributions its origins report. A
     contribution through a target that arrives later finds the counter
     ended and aborts as one to a destroyed counter does, except a put with
     signal from another process, which names the counter by index only and
     decrements whichever counter has the index then: the next
     CmiCounterCreate or CmiCounterCreateFrom on this PE may take it at once.
   * A counter passed as `local` to a CmiPut or CmiGet must not be migrated
     until those transfers have completed, as for CmiCounterDestroy: their
     completion decrements it through a pointer to its freed record, with no
     check.
   * Processes still attached to c are not waited for. Their later
     registrations and notices are dropped, as after a destroy.
   Quiescence detection: the contributions that c has received and that no
   started round has consumed stay created and not processed (a destroy
   would report them processed); the counter CmiCounterCreateFrom makes
   processes them with the round that consumes them. */
void CmiCounterMove(CmiCounter c, CmiCounterState *out);
/* A counter on the calling PE, which becomes its owner PE, in the state
   that CmiCounterMove wrote, with a new index and generation: targets of
   the migrated counter are stale, and the owner makes new ones. The armed
   round continues with its N and the contributions it has received; the
   word may be 0 or less, with early contributions of the next round, which
   the next re-arm counts (it may fire the round at once). The round numbers
   continue, CmiCounterFiredMsg's round among them. action is the counter's
   action on this PE: a function or handler of this PE, but an action if the
   migrated counter had one and none if it had none; flags must be the
   migrated counter's. Every build aborts otherwise, and on a state that
   CmiCounterMove does not write. The contributions that had landed before
   the migration are not counted again: CmiCounterLanded starts at 0, and a
   destroy waits only for the contributions the notices of this counter
   report. Quiescence detection sees them as landed and not processed, as
   CmiCounterMove left them: the next round's action processes them with
   its N, or a destroy in that round reports them. With
   CMI_COUNTER_CHECK_ROUNDS, an origin that attaches to a target of the new
   counter starts its count at 0 while the rounds armed continue, so the
   round check is weaker for it (it can run ahead undetected), never
   wrong. */
CmiCounter CmiCounterCreateFrom(const CmiCounterState *s,
                                CmiCounterAction action, int flags);

/* Targets (owner PE): piece `piece` of r (or CMI_PIECE_ALL) with counter c.
   r may be NULL (a counter alone, for CmiSignal); c may be NULL (puts are not
   counted). r and c must belong to the calling PE.
   A put without a counter tells no one that it has landed. During the
   run, a message from the origin saying it has put is no sign, since it
   can arrive before the data; nor is the put's local completion, which
   means only that src may be reused. From another process, the owner
   learns it from quiescence detection (Charm++), which counts such puts
   until they land, or at teardown: the origin detaches with a done
   callback and sends its message from there, and the region's destroy,
   called once the owner has every origin's message, completes only after
   every such put has landed (CmiRegionDestroy). Within the owner's process
   the data is in place when CmiPut returns, except for a device put, whose
   data is in place at its completion; the detach notice waits for it. When the owner must know
   during the run, give the target a counter: one with no action costs the
   same, one atomic decrement where the put lands, and CmiCounterValue
   shows it. For a device region, quiescence flushes nothing: after it, and
   before device work uses the data, the owner calls
   CmiRegionLandedUncounted (puts without a counter) or CmiCounterLanded (a
   counter); a CmiCounterValue that returns 0 or less flushes a counter with
   no action, and a counter with an action is flushed at its firing. */
CmiTarget CmiTargetMake(CmiRegion r, int piece, CmiCounter c);

/* Origins (any PE). An attachment is one origin's handle on a target; the
   attachments of one process to one region (or counter) share one
   registration with the owner. Any PE of the process may use an
   attachment, several at once. In a host peer of the owner (+ipc), the
   first attachment to a target of that process maps its shared counter area
   and, for a region from CmiRegionAlloc, its region arena; in +ipcmode
   xpmem, each attachment to a region of user memory attaches the piece's
   pages, until it is detached or the owner's destroy detaches it. */
CmiAttachment CmiAttachTarget(const CmiTarget *t);
/* Ends the attachment. Every CmiPut, CmiGet and CmiSignal through it, on
   any PE, must have returned before it is detached: a detach while such a
   call is still running through the handle is an error that no check
   catches (the call can use the registration after the notice has freed
   it, or, in +ipcmode xpmem, copy through an attachment the detach has just
   removed, and fault). Transfers those calls issued that are still in
   flight are allowed: the detach notice waits for them to complete
   locally, and their sources are read until then, so keep them unchanged.
   The handle is invalid
   afterwards: a put, get, signal, detach or CmiAttachmentInFlight through it
   aborts ("detached already") until 4096 later detaches in the process have
   passed, after which the handle may be reused for another attachment, once
   its transfers in flight have completed.
   done, if not NULL, says when the owner has taken the detach into account:
   * done waits for the whole process, not only for a. The process sends
     one notice per region (or counter), when its last attachment to it is
     detached, by whichever PE, and once its transfers in flight through it
     have completed locally. While another PE of this process still holds
     an attachment to the same region, done waits for that PE's detach too.
   * done(arg) runs once, on the calling PE, from its scheduler (never
     inside this call), after the owner PE of every region and counter
     behind the attachments has applied the detach notice that covers them.
     From then on, a destroy of those objects waits for every contribution
     this process reported, so a message the callback sends to the owner is
     a safe point for the owner to destroy (CmiRegionDestroy).
   * An attachment whose registration the owner had already ended when
     this call ran is not waited for: the owner's detach request (sent by
     a destroy with CMI_DESTROY_DETACH_ALL, or in answer to an attach to an
     object already destroyed) was handled in this process, which built
     the notice then, or builds it once its transfers in flight complete,
     and the owner is destroying or has destroyed the object. If nothing
     is left to wait for, done still runs from the scheduler.
   Quiescence detection does not count a pending done: the owner's reply
   to the notice and the message that runs done are plain Converse
   messages. Charm++ must count it before relying on it (phase 4 of the
   design).
   With done NULL nothing is requested and no extra message is sent. Puts,
   gets and signals cost the same either way. */
void CmiDetachTarget(CmiAttachment a, CmiDoneFn done, void *arg);
/* The batch forms send one message per owner process. CmiAttachTargets
   writes n attachments to out; an invalid target aborts. CmiDetachTargets
   runs done once, after the notices covering all n attachments have been
   applied (as for CmiDetachTarget). */
void CmiAttachTargets(const CmiTarget *t, int n, CmiAttachment *out);
void CmiDetachTargets(CmiAttachment *a, int n, CmiDoneFn done, void *arg);

/* Writes bytes from src at offset within the target's piece, and decrements
   the target's counter, if it has one. srcLayout must be NULL. Returns
   CMI_REGION_OK, or an error code and does nothing. Within the owner's
   process and from a host peer through shared memory, the data are in
   place and the counter decremented when CmiPut returns, except for a
   device put.
   A device put: into a device region, or with a stream (NULL is the
   default stream for a device region). src may be device or host memory.
   Within the owner's process and from a host peer into a device region
   through its IPC mapping, the copy is issued on stream before CmiPut
   returns, after the work already queued there and before any queued
   later; the counter, and local, are decremented from this PE's scheduler
   once the copy and the work queued on stream until this PE's next
   scheduler iteration have completed (see "Device memory" below). From any
   other process into a device region it is a put with signal through the
   network, issued from this PE's scheduler once the work queued on stream
   has completed, which includes work the handler queues there after
   CmiPut; where the network has no put with signal or no one-sided
   transfers (+nordma), it is staged through host memory: a copy of src on
   stream into pinned memory before CmiPut returns, as within the process,
   then the put message from this PE's scheduler, and the owner's copy into
   the region, after which the counter is decremented. On every path src is
   read until local's decrement: work queued on stream after CmiPut must
   not change src before then. stream must not be destroyed before this
   PE's next scheduler iteration. Error-checking builds abort on device
   memory as src of a put that is not a device put. A device put to another
   process without the IPC path returns CMI_REGION_EUNSUPPORTED for a host
   region with a stream, where this process's device operations lack the
   network members and the put would take the network, and for device
   memory as src whose allocation cannot be found when the put would take
   the network (see "Device memory" below).
   When src may be reused: local, if not NULL, is a counter of this process
   decremented once src may be overwritten; a completion that comes before
   the local counter's re-arm is not an error, and counts toward its next
   round. Without local: within the owner's process, from a host peer
   through shared memory, and to another process when a put that is not a
   device put travels as a message (CmiRegionPutMessageMaxBytes), src may be
   reused when CmiPut returns; a put with signal reads src until its local completion, which
   only local shows. So without local, change src only when something else
   says the put has landed (for example the owner's next round of data,
   design 4.5), or keep a separate buffer per round. A device put's src
   and a device get's dst must stay allocated, not only unchanged, until
   local's decrement, or, without local, until CmiAttachmentInFlight(a) is
   0; a reply from the owner does not show it (the network registration of
   src or dst is released at the local completion). */
CMI_WARN_UNUSED_RESULT int CmiPut(CmiAttachment a, size_t offset,
                                  const void *src, size_t bytes,
                                  const CmiLayout *srcLayout, CmiCounter local,
                                  void *stream);
/* Reads bytes at offset within the target's piece into dst; decrements local
   once they are in place (within the owner's process, from a host peer
   through shared memory, and for 0 bytes, before CmiGet returns, except for
   a device get within the process or through IPC). The target's counter is
   not touched. A device get (from a device region, or with a stream)
   copies on stream and decrements local once the copy has completed, as a
   device put does; from another process without the IPC path it is a
   one-sided get through the network, or, where the network has no put
   with signal or no one-sided transfers, a staged get (the get request, the owner's copy
   out of the region, the reply, and for device memory as dst a copy into
   it on a stream of the runtime's), issued once the work queued on stream
   has completed (including work the handler queues there after CmiGet),
   and local is decremented once the data is in dst. Work queued on stream
   after CmiGet may not see the data in dst until local's decrement:
   through the network and staged it runs before the read is issued. It
   returns CMI_REGION_EUNSUPPORTED, from another process without the IPC
   path, for a host region with a stream, where this process's device
   operations lack the network members and the get would take the network,
   and for device memory as dst whose allocation cannot be found when the
   get would take the network.
   A device get's dst stays allocated as CmiPut states for a device put's
   src. Error-checking builds abort on device memory as dst of a get that
   is not a device get. */
CMI_WARN_UNUSED_RESULT int CmiGet(void *dst, size_t bytes,
                                  const CmiLayout *dstLayout, CmiAttachment a,
                                  size_t offset, CmiCounter local,
                                  void *stream);
/* A contribution with no data: decrements the target's counter. */
CMI_WARN_UNUSED_RESULT int CmiSignal(CmiAttachment a);

/* The transfers through a that were issued and have not completed locally:
   a put with signal to another process until its local completion (its
   source is read until then), and a get from another process until its data
   is in dst. A transfer that is complete when its call returns is never
   counted: one within the owner's process, one from a host peer through
   shared memory, a signal or a put that is not a device put that travels
   as a message, and one the
   network completes during the call (a put it copies into its own buffer;
   any transfer through libfabric's shared-memory provider, which LCI's ofi
   backend uses between two processes of one node). The count is a's
   own: transfers through other attachments of the process, to the same
   region or not, do not change it. A device put or get is counted from the
   call until its copy has completed (staged: a put until its message is
   sent, a get until its data is in dst). Any PE of the process; an acquire load,
   so once it returns 0, every transfer through a has completed locally and
   has decremented its local counter. For a runtime that migrates the
   object that issued the transfers (Charm++ will not pack an origin object
   while this is above 0 for one of its attachments, since the pack frees
   the transfers' sources and destinations; design 10.3). Every build aborts
   on an attachment that was detached, as for CmiPut. */
int CmiAttachmentInFlight(CmiAttachment a);

/* Between processes, a CmiPut of at most this many bytes travels as one
   message carrying the data and the signal, a larger one as a put with
   signal: +put_message_max_bytes, by default 0 where the put with signal is
   one network operation, and where it is emulated (a write, then a message)
   the most data whose message fits one eager send. SIZE_MAX where every put
   to another process is a message (+nordma, no put with signal). */
size_t CmiRegionPutMessageMaxBytes(void);

/* Quiescence detection (design 4.8), for Charm++: fn(created, processed) is
   called with what this process created and processed. Created: a put or
   signal when issued, into a counter with an action, or to another process
   through the network (plus one for a local counter with an action); a get
   from another process through the network when issued; k for a
   CmiCounterContribute of weight k into a counter with an action. Processed: a
   round's N when its action starts, or when the counter's message drops it
   after CmiCounterDestroy; a contribution through the network with no round
   (a put without a counter, or into a counter with no action) where it
   lands; such a get at its completion; the unconsumed contributions of a
   counter destroyed in a partly filled round, or with a fired round whose
   action had not started. Within a process, and from a host peer through
   shared memory (+ipc), a contribution with no round and a get are not
   counted: they have landed when the call returns; a contribution into a
   counter with an action is counted as above. A device put or get is
   also created when issued and processed when its copy has completed. The
   two balance,
   summed over the processes, once nothing is in flight and every fired
   round's action has started or been dropped. fn runs on any PE thread of
   the process, from the scheduler and from completion callbacks at poll
   time, so it must be thread-safe and must not block. Install it before the
   first contribution, or the counts never balance. Process-wide; NULL
   removes it. */
typedef void (*CmiRegionQdFn)(int created, int processed);
void CmiRegionSetQdHook(CmiRegionQdFn fn);

/* Device memory. Reconverse does not call CUDA or HIP itself for regions:
   the layer above installs a table of device operations once per process,
   before the first device region or device put (Charm++ builds one on
   HAPI). Reconverse has two of its own: CmiDeviceOpsNative, on the CUDA or
   HIP runtime in a build with RECONVERSE_ENABLE_CUDA or _HIP (NULL
   otherwise), and CmiDeviceOpsMock, in which device memory is host memory
   on two devices and a copy completes one scheduler iteration after it is
   issued, for tests without a GPU. The mock's same-host members model
   CUDA IPC over the region arena: with +ipc and a host peer, its device
   memory comes from the region arena, an IPC handle names an arena range,
   and an open maps the owner's arena (memory outside the arena has no
   handle).
   A device put or get from a host peer (+ipc in both processes) is a copy
   through this process's IPC mapping of the owner's allocation, opened at
   the first attachment of a registration and closed when its detach
   notice is sent; the copy is issued and completed as within the owner's
   process, and its completion decrements the counter through the shared
   counter area. Without +ipc, from another host, when the owner's device
   is not visible here, when the open fails, and under +region_device_ipc
   off, it goes through the network: a put with signal into the owner's
   device region or a one-sided get from it, entered in the batch below
   with a 0-byte copyAsync and issued from this PE's scheduler at the
   batch's completion, so after the work queued on the stream. A 0-byte
   device put or get through the network is the exception: it does not
   wait for the stream, and local is decremented at the call (a put's
   counter when its message lands).
   Where the network has no one-sided transfers (+nordma, a backend without
   them, as LCW), or no put with signal, device puts and gets are staged
   through host memory: a put copies src on stream into a pinned buffer (a
   batch entry), and the batch's completion sends the put message from it
   (local then); the owner copies the message into a pinned buffer and
   into its region on runtimeStream of the region's device, and decrements
   the counter (or counts the put landed) at that copy's completion. A get
   waits for the stream as through the network, then sends the get
   request; the owner copies out of its region on its runtime stream and
   replies at that copy's completion; a reply into device memory is copied
   in on runtimeStream of dst's device, and local is decremented at that
   copy's completion. No flush: every copy's completion is observed. The
   process's PEs share one pool of pinned buffers, kept for reuse up to
   64 MiB of unused ones. 0-byte staged transfers are those of the
   network path. A staged put or get travels in one message, so it carries
   at most about 2 GiB (INT_MAX bytes less the message's header), as every
   put or get to another process that travels as a message does; a larger
   one aborts ("split the put", "split the get"). In a run of several processes where the network has
   one-sided transfers and put with signal, CmiRegionCreate registers every
   device region with the network (GPUDirect), whichever path its transfers
   take; +nordma, or a network without put with signal (+lci_no_put_signal),
   avoids that, since no device transfer then uses the registration. The
   NIC registers device memory through GPUDirect RDMA (the peermem kernel
   module, or DMA-BUF): a region's memory, and a device source or get
   destination through the network. Where it refuses (LCI throws, unless
   LCT_ABORT_ON_ASSERT=1), the transfers are staged instead: a region
   refused at CmiRegionCreate is reached from other processes through
   staging (host memory: messages), and a source or destination refused at
   a transfer stages that transfer and later ones from or into its
   allocation, with one notice per process for each. The network path needs allocationBase and allocationId in
   the origin's table: the source (get: destination), when it is device memory, is registered once per allocation and kept
   (+region_device_reg_cache, default 1024), checked against the
   allocation's id at every later transfer (staging registers nothing). Device memory for which no
   registration can be obtained (either call fails, or the range runs past
   the allocation) is refused with CMI_REGION_EUNSUPPORTED and one notice
   per process; host memory goes ahead. A host peer that uses the network
   prints one notice saying why. On the owner, a counter whose round
   received such a write runs flushRemoteWrites for the region's device
   once before its action (a counter with no action: in CmiCounterValue,
   on its owner PE, when it reads the round complete), so device work the
   action issues sees the data; a get's local counter does the same for
   the destination's device; CmiCounterMove flushes a partial round's
   writes, and the destroy of a device region registered with the network
   flushes its device before done runs. CmiCounterLanded flushes the
   network writes the counter's count includes, and
   CmiRegionLandedUncounted those of the puts without a counter that the
   region's count includes. Device work sees a network write into a device
   region only after one of these calls, on the owner PE, that covers it; a
   CmiSignal from another process writes no device memory and sets no
   device for a firing to flush, so the firing of a counter fed only by
   signals does not make a put without a counter visible to device work. A get without local
   is never flushed:
   device work may not see the data in dst even once CmiAttachmentInFlight
   is 0. Where neither path exists (this process has no device operations,
   a table without allocationBase or allocationId where the network has
   the transfer), such device puts and gets return CMI_REGION_EUNSUPPORTED, with one notice.
   CmiPut and CmiGet issue a device copy with copyAsync on the caller's
   stream before they return, and abort if it fails. The completions are
   batched: a PE's device puts and gets on one stream of one device (the
   device copyAsync returns; the NULL stream is a different stream on each
   device) share one onComplete, recorded when a put or get on another
   stream or device comes, at 256 of them, and at the end of each scheduler
   iteration (after each handler). The
   batch's completion decrements each counter once, by the number of the
   batch's puts it received. The completion is recorded on the stream after
   whatever the handler queued there after its puts, and so also waits for
   that work: a program that wants the decrement when the copies land, while
   it computes, puts on a stream of its own (ordered after the producer with
   an event), not on the stream of the computation. A stream with copies
   in an open batch must not be destroyed before the PE's next scheduler
   iteration; a handle reused by a new stream meanwhile would carry the
   completion on the new stream. Within the owner's process, a device put
   lands at its completion; only a detach notice, and the destroy that
   waits for it, wait for a device put without a counter. */
#define CMI_DEVICE_NONE (-1)    /* pointerDevice: not device memory */
#define CMI_DEVICE_MANAGED (-2) /* pointerDevice: managed (unified) memory */
typedef struct CmiDeviceOps {
  /* the device p is on, CMI_DEVICE_NONE or CMI_DEVICE_MANAGED */
  int (*pointerDevice)(const void *p);
  /* n bytes from src to dst on stream, after its queued work; either may be
     host or device memory, of any device. n may be 0: nothing is copied.
     Returns the stream's device, or a negative value if the copy could not
     be issued */
  int (*copyAsync)(void *dst, const void *src, size_t n, void *stream);
  /* fn(arg) runs on the calling PE, from its scheduler, once the work queued
     on stream before this call has completed; dev is the stream's device,
     as copyAsync returned it for that work */
  void (*onComplete)(void *stream, int dev, void (*fn)(void *), void *arg);
  void *(*allocDevice)(size_t n, int devId); /* NULL on failure */
  void (*freeDevice)(void *p);
  /* runs the completions that are ready on the calling PE; called at
     scheduler iterations while this PE has device copies outstanding;
     returns how many ran (may be NULL where onComplete's own polling runs
     them, as HAPI's does) */
  int (*poll)(void);
  /* The same-host members (optional; a table without allocationBase,
     ipcGetHandle, ipcOpen or ipcClose has no same-host device path, and
     its transfers to a host peer go through the network, which needs
     allocationBase and allocationId too). Each leaves no error pending in
     the device runtime when it fails. */
  /* *base and *bytes receive the first address and the size of the
     allocation holding p; 0 on success. It names the same allocation that
     allocationId numbers: the range of an id, never a larger or smaller
     unit (a pool, a page). */
  int (*allocationBase)(const void *p, uintptr_t *base, size_t *bytes);
  /* writes the IPC handle (at most 64 bytes) of the allocation at
     allocBase, which is always an allocation's base; 0 on success. Every
     call for one allocation writes the same bytes, and bytes it does not
     set must be zero (the runtime passes a zeroed buffer): a host peer
     keys its mappings on all 64 bytes */
  int (*ipcGetHandle)(void *handle64, const void *allocBase);
  /* maps the allocation of handle64, exported by another process, on the
     calling PE's current device; its base in this process, or NULL */
  void *(*ipcOpen)(const void *handle64);
  /* unmaps a base ipcOpen returned; it may run on another PE of the process
     than the open did, whose current device may differ, so a table whose
     runtime needs it makes current the device that was current when the
     mapping was opened (CmiDeviceOpsNative records it at the open) */
  void (*ipcClose)(void *mappedBase);
  /* a 64-bit key of device dev, equal in every process that sees the
     device (a hash of its UUID), and unequal between devices; 0 if
     unknown. With numDevices, an origin finds whether the owner's device
     is visible to it; without them it tries the open. */
  uint64_t (*deviceKey)(int dev);
  int (*numDevices)(void); /* devices visible to this process */
  /* The network members. */
  /* makes the writes the network has completed into device dev's memory
     visible to device work issued after this call. Called on the PE that
     owns a counter whose round counted such writes (puts into a device
     region, or a get into device memory with that counter as local):
     before the counter's action runs (see "Device memory" above), when
     CmiCounterValue finds a counter with no action complete, in
     CmiCounterLanded, and in CmiCounterMove; on the PE that owns a device
     region, in CmiRegionLandedUncounted when network puts without a counter
     have landed in it, and in the destroy of a device region registered
     with the network. dev need not be
     the calling PE's current device: the member makes dev current for the
     flush and restores the previous one. Optional: NULL where no flush is
     needed */
  void (*flushRemoteWrites)(int dev);
  /* *id receives a number naming the allocation that holds p, never reused
     for another allocation of this process; 0 on success. With
     allocationBase, it registers device sources and destinations with the
     network once per allocation. Required for the network path: a table
     without either has none, and its device puts and gets to another
     process without the IPC path return CMI_REGION_EUNSUPPORTED */
  int (*allocationId)(const void *p, uint64_t *id);
  /* The staging members, required: staging through host memory uses them
     where the network has no one-sided transfers (or no put with signal),
     and the layer above cannot know which network a run will have. */
  /* n bytes of page-locked host memory, which copyAsync reads and writes
     asynchronously on a stream of any device of the process (the process's
     PEs share these buffers); NULL on failure */
  void *(*allocPinned)(size_t n);
  void (*freePinned)(void *p);
  /* a stream of device dev for the runtime's own copies, the same one at
     every call from one PE; copyAsync returns dev for it. Called on the PE
     that uses it */
  void *(*runtimeStream)(int dev);
} CmiDeviceOps;
/* Installs ops for the process, from any PE; the table must outlive the
   run. Installing the same table again is allowed; another one aborts.
   Aborts if pointerDevice, copyAsync, onComplete, allocDevice,
   freeDevice, allocPinned, freePinned or runtimeStream is NULL. */
void CmiRegionSetDeviceOps(const CmiDeviceOps *ops);
/* The IPC mappings of other processes' device allocations that this
   process holds: one per allocation an attachment reaches, closed once the
   last registration using it has sent its detach notice. */
int CmiRegionDeviceIpcMappings(void);
/* For a runtime that carries some device transfers itself (Charm++ sends
   the puts and gets of an element that may migrate as messages, and copies
   them in and out of its device regions):

   CmiDeviceCopyNotify issues copyAsync(dst, src, n, stream), after the work
   queued on stream, as an entry of the calling PE's device batch (see
   "Device memory" above). fn(arg) runs on the calling PE, from its
   scheduler, at that batch's completion: once the copy and the work queued
   on stream before it have completed. The batch's completion is recorded at
   the PE's next scheduler pass, so it also waits for work queued on stream
   after the call until then. It may run
   inside a call of the table's poll by the layer above, so it must not wait
   for another device completion. n may be 0: fn then runs once the
   stream's queued work has completed. Quiescence detection counts the entry
   from the call until fn has returned. It aborts if no device operations
   are installed, if fn is NULL, or if the copy cannot be issued. */
void CmiDeviceCopyNotify(void *dst, const void *src, size_t n, void *stream,
                         void (*fn)(void *), void *arg);
/* The process's pinned buffers, the ones staged transfers use: at least n
   bytes of the table's allocPinned memory, which copyAsync reads and writes
   asynchronously on a stream of any device of the process. Give each back
   once its copies have completed, from any PE of the process, with the n
   it was taken with. Acquire aborts if no device operations are installed
   or no memory can be allocated. */
void *CmiDeviceStagingAcquire(size_t n);
void CmiDeviceStagingRelease(void *p, size_t n);
/* CmiDeviceOpsNative's copyAsync returns the stream's device:
   cudaStreamGetDevice (CUDA 12.8 and later) or hipStreamGetDevice; for the
   NULL stream, and with CUDA before 12.8, the device current at the CmiPut
   or CmiGet call, which must then be the stream's. Each completion's event
   is recorded on that device. */
const CmiDeviceOps *CmiDeviceOpsNative(void);
const CmiDeviceOps *CmiDeviceOpsMock(void);
/* The calling PE's current device under the mock, 0 or 1 (0 at start); the
   mock's copyAsync returns it as the device of every stream. */
void CmiDeviceOpsMockSetDevice(int dev);

#ifdef __cplusplus
}
#endif

#endif /* CONV_REGION_H */
