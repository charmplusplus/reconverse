# Regions, counters and targets

This chapter describes the Converse layer of the persistent family: regions,
counters, targets and attachments (`include/conv-region.h`), as implemented in
`src/conv-region.cpp` (counters, regions, targets, the data paths),
`src/conv-region-attach.cpp` (attachments and the attach protocol),
`src/conv-region-shm.cpp` (the memory a process shares with the other
processes on its host), `src/conv-region-device.cpp` (device regions: the
device operations, the batches of device copies, the mock operations) and
`src/conv-region-device-native.cpp` (the CUDA and HIP operations), with the
shared definitions in
`src/conv-region-internal.h`. The design, including the parts not built yet,
is charm's `doc/persistent-family-design.md`; section numbers below refer to
it.

What exists today: contiguous host memory, with the origin on the owner's PE,
on another PE of the owner's process, or in another process. With `+ipc`, a
process on the owner's host (a host peer) decrements the owner's counters
through the owner's shared counter area, and copies into the owner's regions
directly where it can map them: regions from `CmiRegionAlloc`, which come
from the owner's region arena, and, in `+ipcmode xpmem`, user memory through
xpmem attachments. Everything else between processes goes through the
network. Device memory and streams work within the owner's process
(phase 6, milestone G1), from a host peer through a CUDA or HIP IPC mapping
of the owner's allocation, with `+ipc` (milestone G2), and from any other
process through the network, GPUDirect (milestone G3a; see "Device memory"
below), or, where the network has no one-sided transfers or no put with
signal, or refuses to register the device memory, staged through host
memory in the put and get messages (G3b).
Strided pieces, variable-size pieces, and device puts and gets to another
process with none of these paths (an origin whose device operations lack
the members of the path the transfer would take) or from or into device
memory whose allocation cannot be found are refused where they would be given
(`CMI_REGION_EUNSUPPORTED`). For a runtime that migrates the owners
and origins of regions and counters (Charm++, design 10.3) there are
owner-side contributions, landed counts, the migration of a counter's state
to another PE, and a count of the transfers in flight through each
attachment.

## Paths by locality

| origin | data of a `CmiPut` or `CmiGet` | decrement | firing |
|---|---|---|---|
| owner's PE, or another PE of its process | `memcpy` by the origin's thread | the origin's thread, on the line | `CmiPushPE` of the counter's message |
| host peer, `+ipc`, region from `CmiRegionAlloc` | `memcpy` through the peer's mapping of the region arena | the origin's thread, on the line through its mapping of the counter area | push onto the owner PE's fired list |
| host peer, `+ipcmode xpmem`, user region | `memcpy` through the handle's xpmem attachment | same | same |
| host peer, `+ipc` shm mode, user region | the network, as below | at the owner, where the network is polled | `CmiPushPE` there |
| host peer without `+ipc`, or another host | the network | same | same |
| `CmiSignal` from a host peer, `+ipc` | none | the origin's thread, through the counter area | push onto the fired list |
| device put or get, owner's process | an asynchronous copy on the stream, its completion batched per PE | the origin's PE, at the batch's completion, k at once | `CmiPushPE` of the counter's message |
| device put or get, host peer, `+ipc`, device region | an asynchronous copy on the stream through the registration's IPC mapping, batched as above | the origin's PE at the batch's completion, k at once, through the counter area | push onto the owner PE's fired list |
| device put or get, any other process, into or from a device region | a put with signal or a one-sided get (GPUDirect), issued from the origin's scheduler at its batch's completion | at the owner, where the network is polled (a get: `local`, at the origin's local completion) | `CmiPushPE` there, after the GPUDirect flush |
| device put or get, any other process, where the network has no one-sided transfers (`+nordma`, LCW) or no put with signal, or refused to register the region's memory or the origin's source (get: destination) | staged through host memory: the origin's copy on its stream into a pinned buffer, the put message (a get: the request, the owner's copy out on its runtime stream, the reply, and a copy into device `dst` on the reader's runtime stream) | at the owner, at its copy's completion on the runtime stream of the region's device (a get: `local`, at the reader's copy's completion) | `CmiPushPE` there, no flush |
| device put or get to another process with no path (the origin's table lacks the network members where the network has the transfer), or device memory whose allocation cannot be found | none: `CMI_REGION_EUNSUPPORTED` | | |

A host peer uses the shared memory only when every piece it needs is there:
a put or get through shared memory needs the piece (arena or xpmem) and the
region's slot (its generation, and for a target with no counter its landed
count) in the owner's counter area, and a put through a target with a
counter needs the counter's line there too. A target says what is shared
(`kTargetCountShared`, `kTargetInArena`) and names the owner process's pid
(`ownerPid`), which names its objects. A put or get through shared memory is
complete when the call returns, as within a process: `local` is decremented
then, and the source may be reused. For the owner's detach request it is a
transfer to another process, counted in flight while it runs (see "The paths
to another process").

## Objects

| object | where it lives | who touches it |
|---|---|---|
| counter line (`CounterLine`) | the counter table (below), in the shared counter area where the process has host peers | the owner PE, and every thread that contributes, host peers' included |
| counter record (`CmiCounterRec`, what a `CmiCounter` points to) | heap of the owner's process | the owner PE only |
| region record (`CmiRegionRec`) | heap of the owner's process | the owner PE only |
| target (`CmiTarget`) | a 256-byte value, copied into messages | read by origins |
| registration (`CmiAttachRec`) | the origin process's attachment table | its PEs, under the table lock, and its in-flight count |
| attachment (`CmiAttachmentRec`, what a `CmiAttachment` points to) | heap of the origin's process, never freed, reused after 4096 later detaches; in a host peer it holds where its mappings reach the target | the origin |

Only atomics are written by more than one thread, or read by other
threads while their owner writes them: the fields of a counter line, a
region slot's landed count, generation and flush word, the heads of the
fired lists, an
attachment's contribution count and in-flight count, and a registration's
state and in-flight count. Everything else has one writer,
which is why the owner's calls (`CmiRegionCreate`, `CmiRegionAddPiece`,
`CmiCounterCreate`, `CmiCounterRearm`, `CmiTargetMake`, the destroys) abort on
any other PE.

## The counter table

Each PE has a slice of up to 65536 counters, the range a 16-bit network
signal can name (5.5); `+counter_table N` lowers the limit. A counter's index
is its place in its owner's slice. A slice is a table of pointers to chunks,
each a page of lines (64 lines of 64 bytes on a 4 KiB page, 128 lines of 128
bytes on Apple's 16 KiB pages). The owner allocates a chunk the first time it
needs an index in it (a page of the shared counter area where the process
has one, below, and ordinary memory otherwise), and publishes it with a
release store; every lookup
(`lineOf(rank, index)`) goes through the chunk table with an acquire load. No
chunk is freed before the process exits, so a late lookup never reaches freed
memory. Each PE has a second table of the same kind, one entry per region
slot (up to 65536 regions): the puts without a counter that have landed in
the region, and the slot's generation, which the destroy increments before
it deregisters or frees the memory, and which an in-process put or get, and
a host peer's through shared memory, checks against its target's.

A line is one cache line (`CMI_CACHE_LINE_SIZE`) and holds only what a
contribution reads or writes:

| field | meaning |
|---|---|
| `word` | contributions still expected in the armed round |
| `generation` | incremented when the counter's destroy completes |
| `armedRounds` | rounds armed so far (the round check) |
| `flags` | `LIVE` while a counter owns the line; `CHECK_ROUNDS`; `HAS_ACTION` for a counter with an action, which host peers read |
| `ownerRank`, `index` | where the counter's message goes, and its number; set when the chunk is allocated, never changed |
| `fireMsg` | the counter's message, a pointer of the owner's process, which only it reads; null for a counter with no action |
| `firedNext` | the next line on the owner PE's fired list, as index + 1 |

The line uses 36 of its 64 (or 128) bytes. Indices are reused least recently
freed first (a FIFO of freed indices), and a reused index has a new
generation.

## The shared counter area

With `+ipc`, a process that shares its host with another (`CmiIpcEnabled()`
and `CmiIpcNumPeers() > 1`) creates, at its first `CmiCounterCreate` or
`CmiRegionCreate`, a POSIX shared-memory object named `/cmi<pid>n<node>c`
(design 5.1), from its pid and its process number (`CmiMyNode()`). It holds, after a header:

- one cache line per rank: the head of that PE's fired list (below);
- per rank, a slice of `+counter_table` lines;
- per rank, its 65536 region slots (landed count and generation, 16 bytes
  each).

It is sized with `ftruncate` and mapped `MAP_SHARED`; pages are allocated
when first written, so a PE with 100 counters uses two pages of it. On Linux
the object is a file in tmpfs (`/dev/shm`), which may be small (64 MiB by
default in a Docker or Kubernetes container), and a first write to a page
that tmpfs cannot allocate is a SIGBUS, with no message. So, on Linux, the
memory is reserved with `posix_fallocate` before it is written: the header
and the fired lists' heads when the area is made, and each chunk page of
lines or region slots when the owner PE takes it (`areaLines`,
`areaSlots`). If the area cannot be made or reserved, host peers use the
network; if a chunk page cannot be reserved, that chunk is private memory
and its targets do not get `kTargetCountShared` (below). Each failure prints
a notice once in every build. On macOS a POSIX shared-memory object is
anonymous memory, not a file of a size-limited file system, so nothing is
reserved there (and `posix_fallocate` does not exist). The header records
the layout (ranks, line and slot sizes, slice and slot offsets) and the
pid and process number of its maker, and is published by storing its magic
last. From then on,
the chunk tables of the owner's PEs point into the area, at the place fixed
by (rank, index), so a line's place in the area is known from the target
alone. A line or region slot made before the area existed stays private,
and a target that names one does not get `kTargetCountShared`; with the area
made at the first counter or region, that happens only if making the area,
or reserving a chunk page of it, failed, which a notice reports.

A host peer opens the area by name (`O_RDWR`, no create) the first time it
attaches to a target of that process with `kTargetCountShared`, under the
module's lock, checks the header (its magic, the line and slot sizes, the
object's size, its maker, and that every offset of the layout lies inside the
object, since the peer computes every line, head and slot from them), and
keeps the mapping until exit, one per owner process. If the open or a check fails, its attachments use the network
for the rest of the run (the failure is kept, a transient one such as EMFILE
included), with a notice.

Every way that a shared-memory path is not taken where it could have been
prints a notice on stderr, once per kind of failure in every build and each
time under `+region_verbose`: the area or the arena could not be made, a
chunk page or an arena range could not be reserved, a peer's object could not
be opened or failed its checks, an allocation did not fit the arena, an xpmem
attachment failed. Each sends the transfers concerned through the network
instead, a large drop in speed between processes on one host. The words are `std::atomic` and lock-free,
hence address-free (static_asserts in `conv-region-internal.h`), so the
peer's mapping at another address works (design 5.2). The area is not part of
the IPC message segment: that segment is 8 MiB by default and already
fills.

## Counting and firing

A contribution of weight k (1 for a put or a signal) is a decrement,
`old = word.fetch_sub(k, acq_rel)`, the same code whether the line is in this
process or in a host peer's area (`decrement()`); if `old > 0` and
`old <= k`, it took the word from above zero to zero or below, completed the
round, and fires. (A contribution through a target has k = 1;
`CmiCounterContribute` makes one of any weight k >= 1 on the owner PE, which
may complete the round and count toward the next.) Within the owner's
process (`contribute()`):

1. read `fireMsg`;
2. the decrement;
3. if it completed the round: `CmiPushPE(ownerRank, fireMsg)`.

The push is the whole of firing. It goes to the owner PE's thread queue,
which any thread may push to, and the scheduler takes it from there; an
action never runs inside a `CmiPut`. `fireMsg` is read before the decrement so
that a destroy completing right after it cannot hand the contributing thread
another counter's message.

### Firing from a host peer: the fired list

A host peer cannot push `fireMsg`, a pointer in the owner's process, and does
not get an IPC block either, as an earlier version of design 5.3 (b) proposed: one preallocated
block per counter index would take space from the owner's message pool for
good (blocks never return to the pool's heap, which is 8 MiB by default),
and would need an allocator variant and a relaxed `CmiPushIpcBlock`
assertion. Instead each rank has a fired list in the area: a lock-free stack
of line indices, whose head is one cache line in the area's header and whose
links are the lines' `firedNext`. A host peer's contribution
(`contributePeer()`):

1. read the line's `HAS_ACTION`;
2. the decrement;
3. if it completed the round and the counter has an action: push the index,
   by `firedNext = head; compare-and-swap(head, firedNext, index + 1)`, with
   release on success.

The owner PE takes its whole list with one exchange (acquire) from
`CmiSchedulerPollIpc`, which every scheduler loop calls, and for each index
pushes `PeState::messages[index]`, never freed, with `CmiPushPE`
(`CmiRegionTakeFired`). An empty list costs that loop one load of the head;
a process without the area tests one pointer (`CmiRegionFiredHeads`), and
one without `+ipc` returns before that. Lists that are only pushed to one
element at a time and only taken whole have no ABA problem: a take has no
second value that can go stale (the IPC pool's lists rely on the same
argument, see shared-memory-ipc.md, "The lists in a segment"). A line is on
its list at most once: it fires again only after a re-arm, which is legal
only once the round's handler has started, and the take reads the whole list
before any of its messages can run. Memory ordering (5.4): every copy comes
before its acq_rel decrement, the firing decrement synchronizes with all
earlier ones, the push releases, the take acquires, and the queue push and
pop carry that to the owner PE's handler.

**Destroy while a push is pending.** A peer's firing decrement and its push
are two steps, and the owner PE takes the index from the list later still;
the owner may complete the counter's destroy anywhere in between.
`completeCounter`'s test for a fired counter whose message is queued, or
about to be, `queued = action && word <= 0 && roundsStarted <
roundsArmed`, covers the whole window: before the push, while the index is
on the list, and once it has been taken and its message queued. After the
firing decrement the word stays at or below 0 and `roundsStarted` stays
below `roundsArmed` until the message's handler starts: a re-arm is legal
only from then on, and the handler runs only after the owner PE has taken
the push from the list and queued the message. So the index is withheld
until then, the handler (finding the counter gone) gives it back, and a new
counter takes the index only after the push has been taken and handled: a
reused index is never on a fired list. A destroy called and not yet
complete when the handler runs is the handler's step 3 below: the round is
consumed and no action runs, as for a firing within the process.
region_counter_mixed's withheld case tests the window: with
`+region_test_take_delay d` (error-checking builds) a PE leaves its fired
list untaken for d ms from when it first finds it not empty; a host peer
completes a round and detaches with a done callback, the owner destroys the
counter on the peer's message while the index is on the list, and a counter
created then must get another index, the old one coming back only once the
round's message has been handled, with no action run. Without the `queued`
test the case fails.

The message is a `FireMsg` (rank, index, generation). Each index has one,
made for the first counter with an action there, reused by every later one
with the new generation, and never freed, so that a push that comes late (in
an erroneous program) never reaches freed memory. Its handler, `fireHandler`,
on the owner PE:

1. finds the record; if the counter is gone or the generation differs, the
   counter was destroyed while its message waited, and the handler gives the
   index back to the free FIFO (below);
2. counts the round as started (`roundsStarted`) and reports the round's N
   to the QD hook as processed;
3. if the counter's destroy has been called (`ObjState::Destroying`),
   stops: the action is dropped. The action then never runs once
   `CmiCounterDestroy` has been called, whether the destroy completes
   before the message is handled (step 1) or after. Without this step, which
   of the two finished first decided whether the action ran, and an action
   that ran could re-arm a counter being destroyed, which aborts, or read a
   paired region whose destroy had completed;
4. for `CMI_COUNTER_AUTO_REARM`, re-arms with the same N, which may queue the
   message again (the next round had already arrived);
5. runs the action: calls the function, or allocates a `CmiCounterFiredMsg`
   and calls the handler with it inline, which frees it.

The message is never handed to user code, so one message per counter is
enough: the counter cannot fire again until its handler has started, because
a re-arm is legal only from then on.

### Re-arm

`CmiCounterRearm(c, n)` on the owner PE: `roundsArmed++`, `armedRounds` is
stored, `word.fetch_add(n)`; a result of 0 or less means the next round (or
more) had already arrived, and the message is queued at once; each action's
re-arm then counts the next. The re-arm is refused, in every build, while
`roundsStarted != roundsArmed`: the armed round's message has not been
handled, and queuing it a second time would corrupt the queue. A counter with
no action has no message; it may be re-armed once its value is at most 0.

The record also keeps `sumArmed` and `sumStarted`, the N summed over the
rounds armed and over those whose action started. `sumArmed - word` is the
number of contributions that have reached the word, at any time, without a
second atomic; the destroy accounting below uses it.

## Owner-side contributions and the landed counts

A runtime that carries some contributions itself needs two things the
target paths do not give: a way to count a contribution that did not come
through a target, and a way to learn that contributions it knows of have
landed when no round fires to say so. Charm++ will need both for migration
(design 10.3). While an owner migrates, its origins send their puts as
messages, which the owner copies into the region and counts. A destroy or a
migration waits until the transfers its origin objects report have landed,
and those can include transfers from a process whose registration has not
reached the owner yet.

`CmiCounterContribute(c, k)`, on the owner PE, is `contribute()` with weight
k: it decrements the word by k and pushes the counter's message if that
completed the round. Every build refuses it on another PE, on a counter
whose destroy has been called, and for k < 1. QD counts it as a contribution
within the owner's process: created(k) into a counter with an action,
processed with its round, and nothing into a counter with no action. It also
adds k to `expected`, the count a destroy waits for (see Destroy), as it
adds k to `sumArmed - word`; otherwise it would make up for a contribution
that a notice reported and that is still in flight, and the destroy would
complete before that contribution landed.

The count check of an error-checking build applies only to a counter that
has been named in a `CmiTargetMake`; `CmiTargetMake` sets
`CmiCounterRec::inTarget`. Such a counter is a target's counter, and a
contribution after its round fired and before the re-arm is a readiness
error, as it is through a target. A counter never named in a target is
taken for a local counter (CmiPut's `local`), whose completions are not
checked. Charm++ will count a staged put's source completion on the origin's
local counter with this call, and that completion may come before the local
counter's re-arm, as a network completion may. A counter used both ways is
checked.

`CmiCounterLanded(c)` returns `sumArmed - word` (`landedOf()`, which the
destroy uses): the contributions that have reached the word by any path.
`CmiRegionLandedUncounted(r)` returns the region slot's landed count. That
count covers the puts without a counter that landed from other processes:
through the network (`regionSignalHandler`, `putDataHandler`) and from host
peers through the area (`putSameHost`). A put without a counter within the
process is not counted: a host put has landed when `CmiPut` returns, and a
device put at its completion, which the detach notice waits for. Both
calls read with acquire, and each update they read follows the data it
counts with release (acq_rel for the word), so the data of every
contribution counted is in place. Both run on the owner PE, since the
record's fields are the owner PE's.

## Migrating a counter

Charm++ will migrate an object that owns counters (design 10.3) by migrating
each counter's state: `CmiCounterMove(c, &state)` on the old PE, and
`CmiCounterCreateFrom(&state, action, flags)` on the new one. The state
holds the counter word, the armed round's N, `roundsArmed` and
`roundsStarted`, and the counter's flags with two bits of the runtime's
(`kStateHasAction`, `kStateInTarget`). `CmiCounterCreate` cannot express a
round in progress: it needs N >= 1 and starts the round with the word at N.

`CmiCounterMove` aborts, in every build, on another PE, on a counter being
destroyed, on a counter paired with a region whose destroy has not been
called, and on a counter whose action is pending.
`CmiCounterActionPending` is `word <= 0 && roundsStarted < roundsArmed` for a
counter with an action, the condition under which a destroy withholds the
index; a pending round's message names the counter by index and
generation, so a migration then would lose the round's action. With no action
pending, the counter's message is not queued and no host peer's push of it
can be on the fired list, so `CmiCounterMove` frees the index at once. It writes
the state, unlinks the counter from its paired regions, whose destroys stop
waiting for its count and are tried again, and ends it as a destroy
completes, except that it does not report the unconsumed contributions to
the QD hook.

`CmiCounterCreateFrom` aborts, in every build, on a state `CmiCounterMove`
does not write: N below 1; more than one round open; for a counter with an
action, the word above 0 while no round is open, or 0 or less while one is
(a pending action, which `CmiCounterMove` refuses); for a counter with no action, no
round open, since its re-arm marks the previous round started; for a counter
with `CMI_COUNTER_AUTO_REARM`, no round open, since `fireHandler` arms its
next round before the action runs. It also
aborts unless the flags are the migrated counter's and it has an action exactly
when the migrated counter had one. It then makes the counter as
`CmiCounterCreate` does, with a new index and generation on the calling PE,
the word, N and round counts from the state, `sumArmed` N while a round is
open and 0 otherwise, and `sumStarted` 0. `sumArmed - word` is then the
number of contributions the counter carries that no started round has
consumed. QD counted them created on the old PE, and the next action's N,
or a destroy's report of unconsumed contributions, processes them on the
new one. `landedBase` keeps that number, and `landedOf()` (so
`CmiCounterLanded` and the destroy) leaves it out: they count only
contributions made to the new counter, which are what its notices report
and its own `CmiCounterContribute` calls add to `expected`.

Contributions in flight when the counter migrates are the caller's to rule
out: Charm++ will wait until the transfers its origin objects report have
landed (the landed counts above) before it migrates the counter. A contribution that
arrives later finds the line's generation changed and aborts, except a put
with signal from another process, which names the counter by index only and
decrements whichever counter has the index then: `CmiCounterMove` frees the
index at once, and the next counter made on the PE takes it if no other
index was free. A local completion holds the record's pointer
(`PutCtx::local`, `GetCtx::local`), so a counter passed as `local` must not
migrate while one of those transfers is in flight, as it must not be
destroyed then. Processes still attached to
the migrated counter are not waited for, and their later notices and
registrations are dropped as after a destroy (see "Late registrations and
notices"); the late_move cases of region_counter_local and
region_counter_mixed test that.

## Regions and targets

A region record holds the base, size and kind, its pieces (offset and size,
in the order added), its slot (its index in the owner PE's region table) and
the slot's generation. In a job of several processes with one-sided support
(not `+nordma`), `CmiRegionCreate` registers the memory with the network on
the owner PE's device (`comm_backend::registerMemory`, `tryGetRMR`); the
destroy deregisters it. A region whose registration the network refuses has
no remote key, and its puts and gets from other processes travel as messages
(device memory: staged; "A registration the NIC refuses"). `CmiTargetMake(r, piece, c)` copies into a target everything
an origin needs without asking the owner: the owner process and PE, the
region's slot and generation, the piece's address in the owner's process,
its displacement from the region's base and its size, the region's remote
key, the counter's index and generation, and the signal that names the
counter (or, for a target with no counter, the region). A target with both a
region and a counter pairs them: each records the other, for the destroy
rule below.

A target is 256 bytes, a size the header fixes with static asserts in C and
C++, together with the places of the fields after the first 160 bytes. Those
96 bytes are reserved for device regions (design phase 6): `devHandle`, 64
bytes, for the CUDA or HIP IPC handle of the region's allocation, which does
not fit in the network key or the layout, since a device region needs those
too; `devOffset`, the region's base minus the base of that allocation; and 24
reserved bytes. `CmiTargetMake` starts from a zeroed target, so they are
zero in every target of host memory, and a later version can give them a
meaning without misreading targets made today. A target travels once per
origin at setup, and Charm++ will send it again when its owner migrates, so
the size costs nothing per put.

## The data paths within a process

`CmiPut` checks the attachment, refuses what is not implemented
(`CMI_REGION_EUNSUPPORTED`) and a put past the piece's end
(`CMI_REGION_ECAPACITY`), and then, on the calling PE:

1. checks that the owner has not ended the registration (a load of its
   state, in every build);
2. checks the target's region: the slot's generation must be the target's
   (one load, every build);
3. counts the contribution on the attachment, for its detach notice;
4. checks the target's counter: its line must be `LIVE` with the target's
   generation, in every build (the line is about to be written anyway);
5. with `CHECK_ROUNDS` in an error-checking build, the round check;
6. reports a created contribution to the QD hook, if the counter has an
   action, and one more if `local` has one;
7. copies the source into the piece;
8. `contribute()` on the target's counter, then on `local`.

The source may be reused when `CmiPut` returns. Memory ordering: the copy
happens before the acq_rel decrement; each later decrement continues the
release sequence, the firing one synchronizes with every earlier
contribution, and the queue push and the owner's pop carry that to the owner
PE (5.4). The same PE and another PE of the process run the same code.

`CmiSignal` is the same without a copy or a region. `CmiGet` checks the
registration and the region as above, copies the piece into the destination
and decrements `local`; it does not touch the target's counter.

## Device memory

A region of kind `CMI_MEM_DEVICE` holds device memory, and a put or get is a
device put or get when its target's region is device memory or its stream
is not NULL. Within the owner's process, from a host peer through an IPC
mapping (see "Host peers: IPC mappings" below), and from any other process
through the network (see "The network path" below), or staged through host
memory where the network lacks the transfer (see "Staging through host
memory" below). Device regions are registered with the network as host
regions are, except where the network has no put with signal: there every
device transfer to another process is staged, no transfer uses the
registration, and `CmiRegionCreate` does not register the region, so its
targets carry no rkey and its destroy runs no flush.

**Device operations.** Reconverse does not call CUDA or HIP for regions. It
calls a table of function pointers, `CmiDeviceOps`, installed once per
process with `CmiRegionSetDeviceOps` before the first device region. The
install is a compare-exchange from null: installing the same table again is
allowed, another table aborts, whether or not the first has been used, so
that no device region or copy ever runs on two tables. The table has the
members G1 uses (`pointerDevice`, `copyAsync`, `onComplete`, `allocDevice`,
`freeDevice`, optional `poll`) and the optional same-host members of G2
(`allocationBase`, `ipcGetHandle`, `ipcOpen`, `ipcClose`, `deviceKey`,
`numDevices`), appended so that a zero-initialized table of G1's members
keeps working; a table without the IPC members has no same-host device
path. G3 appends the network members: `flushRemoteWrites(dev)` (the
GPUDirect flush, NULL where none is needed) and `allocationId(p, &id)` (a
number naming the allocation that holds `p`, never reused in the process),
which the registration cache needs with `allocationBase`; without them every
network transfer registers its own source or destination. G3b appends the
staging members, `allocPinned`, `freePinned` and `runtimeStream(dev)`,
required at install (see "Staging through host memory" below).
Charm++ will install a table built on HAPI (G5: `hapiAllocationBase`,
`hapiIpcGetMemHandle`, `hapiIpcOpenMemHandle`, `hapiIpcCloseMemHandle` and
a per-device variant of `hapiMyDeviceKey`). Two tables come with
reconverse:

- `CmiDeviceOpsNative` (`conv-region-device-native.cpp`), in a build with
  `RECONVERSE_ENABLE_CUDA` or `RECONVERSE_ENABLE_HIP`: `cudaMemcpyAsync` or
  `hipMemcpyAsync` with the default direction, and a completion that is an
  event recorded on the stream. Events come from a per-PE pool per device
  (created once, recorded many times). Each PE keeps a FIFO of pending
  completions per stream and device (the NULL stream is a different stream
  on each device), and the poll queries only the oldest event of each FIFO,
  since events on one stream complete in order; one device's completions do
  not wait behind another's.
  An event must be recorded on its stream's device (design Q66), and the
  completion is recorded later than the copy, at the batch's end, when
  another device may be current. So `copyAsync` returns the stream's device:
  `cudaStreamGetDevice` (CUDA 12.8 and later) or `hipStreamGetDevice`; for
  the NULL stream, and with CUDA 12.0 to 12.7, the device current at the
  call, which the program must have made the stream's (as a kernel launch on
  the stream needs). It does so for a 0-byte copy too, without copying. The
  core keys the batch on that device and passes it to `onComplete`, which
  makes it current around `cudaEventRecord` and restores the previous one.
  The driver API (`cuStreamGetCtx`) would answer for any stream on CUDA 12.0
  to 12.7; the library links `libcuda` since G2 (for `cuMemGetAddressRange`,
  below), but the rule above stays.
  The same-host members are the legacy IPC calls: `allocationBase` (base
  and size) is `cuMemGetAddressRange` (the runtime has no call for it; the pointer's
  device is made current first, so that its primary context is) or
  `hipMemGetAddressRange`; `ipcGetHandle` is `cudaIpcGetMemHandle` or
  `hipIpcGetMemHandle`, always given the allocation's base: HIP's handling
  of an interior pointer is the risk (CkChannel passes interior pointers on
  CUDA only), and the base serves both. `ipcOpen` is
  `cudaIpcOpenMemHandle` or `hipIpcOpenMemHandle` with lazy peer access, on
  the calling PE's current device; `deviceKey` is the 64-bit FNV-1a of the
  device's UUID (`cudaDeviceProp::uuid`, `hipDeviceGetUuid`), kept per
  device. Every failure clears the runtime's pending error and returns a
  failure value. Memory from the VMM allocator (`cuMemCreate`) has no
  legacy handle (G0's E3); HAPI's vmm pool aborts with more than one
  process, and its default pool is `cudaMalloc` arenas, so legacy handles
  suffice until the vmm pool runs with several processes.
  `flushRemoteWrites` (CUDA 11.3 and later) asks
  `cudaDevAttrGPUDirectRDMAWritesOrdering` once per device and, below
  `cudaGPUDirectRDMAWritesOrderingOwner`, calls
  `cudaDeviceFlushGPUDirectRDMAWrites(TargetCurrentDevice, ToOwner)` with the
  device made current and the previous one restored (G0's E2: the attribute
  is 0 on every A100 and A40; 1.0-1.1 us median, safe while another thread
  uses a stream). HIP has no such call and the HIP table sets none: the
  switch is the one assignment in `makeNativeOps`, to be made only if G0's
  E1/E2 kernel checks on MI250X find stale data (decision Q102). `allocationId`
  is the driver's buffer id (`CU_POINTER_ATTRIBUTE_BUFFER_ID`,
  `HIP_POINTER_ATTRIBUTE_BUFFER_ID`), one driver call.
- `CmiDeviceOpsMock` (`conv-region-device.cpp`), for tests without a GPU:
  device memory is host memory from `malloc`, recorded with its device (two
  devices) so that `pointerDevice` answers for any address inside an
  allocation. Each PE has a current device (`CmiDeviceOpsMockSetDevice`, 0
  at start), which `copyAsync` returns as every stream's device, as CUDA
  before 12.8 does. Each PE keeps one queue of copies and completions in issue
  order, whatever their stream; its poll runs what was queued before its
  previous poll, so a copy lands, and its completion runs, one scheduler
  iteration after it was issued. A program that reads a region before the
  counter fires, or reuses a source before its local counter fires, sees the
  old bytes. Its same-host members model CUDA IPC over the region arena:
  where the process has host peers (`+ipc`), `allocDevice` takes the memory
  from the region arena; `ipcGetHandle` describes an arena range (owner
  process, pid, offset, size, device, and a serial number per allocation,
  so that an allocation at the same place has another handle), and fails for
  memory outside the arena, as for VMM memory; `ipcOpen` maps the owner's
  arena through the existing peer mapping (`peerArenaAt`) and records the
  range as memory of the handle's device, so that `pointerDevice` answers
  for it as CUDA does for an opened pointer; `ipcClose` removes the record
  (the arena stays mapped). The key hashes the host name and the device, so
  both processes of a host see the same two devices. A peer copy under the
  mock is the same `memcpy` at the issuing PE's next poll, into shared
  pages, so the control flow, reference counts, notices, QD and the
  fallback all run in the CPU suite; only the CUDA and HIP calls, and the
  visibility of device writes to the owner, need a GPU. Its
  `flushRemoteWrites` does nothing (tests count calls through a forwarding
  table) and its `allocationId` is the allocation's serial number. Its
  device memory is host memory, so the network path runs over LCI (ofi
  tcp) in the CPU suite too; only the GPUDirect registration, the flush's
  effect and the device's view of the data need a GPU.

**Checks.** `CmiRegionCreate` asks `pointerDevice` about the first and the
last byte: managed memory is refused for both kinds (`CMI_DEVICE_MANAGED`;
design P12: a NIC registration or an xpmem attachment of managed memory
does not work, and a host region may become either), device memory must be
on `devId`, host memory given as `CMI_MEM_DEVICE` and device memory given as
`CMI_MEM_HOST` are refused. The memory must be one allocation: only the two
ends are checked. `CmiRegionAlloc` takes device memory from `allocDevice` and
the destroy gives it back with `freeDevice`. A put larger than its piece
returns `CMI_REGION_ECAPACITY` before anything is issued, as for host memory.
In error-checking builds (design Q65), `CmiPut` and `CmiGet` check, at
their entry, the source of a host put and the destination of a host get
with `pointerDevice`, and abort on device memory: every host path (the
`memcpy` within the process or from a host peer, the put message, the
put-with-signal source, the get reply's destination, the RMA get's
destination) would otherwise read or write device memory as host memory.
Production builds do not check.

**Issue.** `CmiPut` and `CmiGet` (`deviceTransfer`) make the checks of a
transfer within the process (the registration's state, the region's and the
counter's generations, the round check), count the contribution on the
attachment for its detach notice, report created(1) to QD for the copy on
top of what a put within the process reports, and raise the attachment's
in-flight count and the registration's `outstanding` count, as a transfer to
another process does. `deviceIssue` then issues the copy with `copyAsync` on
the caller's stream before the call returns (design P2), and aborts if it
fails, so that work the caller queues on the stream after the call runs
after the copy, and adds the copy's entry to the PE's open batch. A 0-byte
copy calls `copyAsync` too, which copies nothing and returns the stream's
device.

**The batch** holds only completions. Each PE (thread-local state in
`conv-region-device.cpp`) has at most one open batch, on one stream of one
device (the device `copyAsync` returned), of entries {counter line, local
counter, handle, registration, put or get}. A copy on another stream or
device records the open batch's completion, after the copy is issued (the
device is known only then); the
256th entry records it at once; and the scheduler records it at every
iteration (`CmiRegionDevicePoll`, called from `CmiSchedulerPollIpc`, which
every loop calls once per iteration, so after each handler). Recording is
one `onComplete` on the batch's stream and device. Batches are reused, so the steady
state allocates nothing. A per-PE count of the open batch and the recorded
batches whose completion has not run lets `CmiRegionDevicePoll` return
after one thread-local load on a PE with no device copies outstanding; the
table's `poll` is called only otherwise.

**Completion** (`batchDone`, on the issuing PE, from its scheduler): each
entry's region and counter are checked against its target's generations,
with the stale-target message of `checkLine` and `liveRegionHere`, in every
build, as the arrival from another process is checked; the handle's target
holds the generations, and the handle is not reused while a copy is in
flight on it. Then each counter that received k of the batch's puts is
decremented once by k (the entries sorted by line), with the count check of
a target's counter; then each local counter by its k; then each copy lowers
its attachment's in-flight count and ends on its registration
(`operationDone`, which sends a detach notice waiting for it); then QD
processes the batch's copies. The completion runs once the copies have
completed on the device, so the data is in place before the decrement that
the owner's firing acquires.

The completion is recorded on the stream when the batch closes, so it also
covers the work the handler queued on that stream after its puts: a put on
the stream of a computation is decremented when the computation ends. One
event per copy, recorded inside `CmiPut`, would avoid that at the cost of an
event record per put; the batch keeps one per batch, and a program that wants
the decrement while it computes puts on a stream used only for its copies,
ordered after the producer with an event (Q71, reconverse#378). For the same
reason the stream must exist until the batch closes, at the latest the PE's
next scheduler iteration: a destroyed stream makes the event record fail
(abort), and a handle reused by a stream created meanwhile would carry the
event on the new stream, which can complete before the copies.

What this gives the rest of the layer: a destroy waits for device puts with
a counter as for any contribution (its counter's landed count rises at the
completion); a detach notice, and with it a destroy (which waits for every
attached process's notice), waits for every device copy of the
registration, including a put without a counter, which no landed count
records within the process; and `CmiAttachmentInFlight` counts a device copy
until its completion, so a runtime does not migrate the object that issued
it before then. Charm++'s layer above (G5) assumes in `countItOf` and
`regionLanded` that a put within the process has landed when `CmiPut`
returns; device puts break that assumption and G5 has to count them at
their completion.

**Copies of the layer above.** `CmiDeviceCopyNotify(dst, src, n, stream,
fn, arg)` lets a runtime that carries some device transfers itself (Charm++
under `+region_messages`: a put into an element's device region arrives as
a message, and the owner copies it in) use the same batches. It calls
`deviceIssue` with an entry of kind `kNotify` that holds `fn` and `arg`, so
the copy is issued on the caller's stream at the call, its completion is
recorded with the batch's, and `batchDone` runs `fn(arg)`
(`deviceEntryDone`) in the batch's order of entries, on the issuing PE,
before QD processes the batch. A 0-byte entry is a wait for the work queued
on the stream. No other state is kept: the entry has no handle,
registration or counter, and the caller learns everything from `fn`. Since `batchDone` runs from
`CmiRegionDevicePoll` and from any call of the table's `poll`, including
one the layer above makes while it waits for a copy of its own, `fn` must
not wait for another device completion; Charm++'s only records its context
and sends itself a message.

### Host peers: IPC mappings

A device put or get from a host peer copies through this process's IPC
mapping of the owner's allocation, on the caller's stream, and is batched
and completed as within the owner's process; the completion decrements the
counter through the shared counter area. It needs `+ipc` in both
processes: without the owner's shared counter area the completion would
need a count message to the owner, which G2 does not send (a run without
`+ipc`, a Charm++ build without `--enable-shmem`, and every rescalable run,
which refuses `+ipc`, take the fallback below).

**The handle.** At the first `CmiTargetMake` of a device region whose
target names the shared counter area, the owner asks the operations for the
allocation's base and size (`allocationBase`), refuses the export if the
region runs past the allocation (a region over two adjacent allocations,
which `checkMemory`'s check of the region's two ends accepts, would reach
past the mapping), exports the handle of that base
(`ipcGetHandle`), and keeps the handle, the region's offset in the
allocation and its device's key in the region (`devHandleState`). The
target carries them (`devHandle`, `devOffset`, `devKey`, and
`kTargetHasDevHandle` when the export worked). A region never made into
such a target exports nothing; a failed export is no error, and its targets
carry no handle. Each region exports its own handle, so the regions of one
allocation carry equal handles only because `ipcGetHandle` must write the
same bytes at every call for one allocation and leave zero what it does not
set (`conv-region.h`); `CmiDeviceOpsNative` zeroes the vendor's handle
before the call. On Frontier (MI250X, ROCm 6.2.4) two exports of one
allocation into uninitialized stack handles differed in bytes 52-63, so an
origin attached to two blocks of one HAPI pool arena opened the allocation
twice (commperf frontier-g5 RERUN2-RESULTS.md, probe job 6193186). HIP
leaves bytes 52-63 of the handle unwritten, and two exports of one base into
zeroed handles are byte-equal (probe job 6194718, IPCPROBE2-RESULTS.md). The
same probe found that HIP's handle records the offset of an exported interior
pointer, while the open returns the allocation base; `exportDeviceHandle`
therefore exports the allocation base and carries the offset in `devOffset`.

**The decision**, at attach (`attachDevice` in `conv-region-shm.cpp`,
called from `attachSameHost` under the attach table lock), per
registration: the first handle of a registration decides, and later
handles reuse its decision. A handle takes the IPC path
(`peerData = kDataDeviceIpc`, `peerPiece = mapped + devOffset +
pieceDisp`) only if all hold: the owner is a host peer (`CmiIpcReaches`);
the region's slot and, for a target with a counter, its line are mapped in
the owner's area; the target carries a handle; this process has device
operations with the IPC members; the
owner's device is visible here (its key is 0, or equals `deviceKey(d)` of
some device d below `numDevices()`); and the open succeeds. The key check
skips the open where it cannot succeed: G0's E3 found that an IPC open
works only when the opener sees the owner's GPU, so in a launch that gives
each process one GPU (Slurm `--gpus-per-task=1`) the check fails without
the 0.1-2.7 ms an open costs, and the notice names the remedy: each process
must see every GPU of the node. How to get that depends on the launcher and
the allocation: on Delta, in an allocation of `--ntasks=2 --gpus-per-node=2`,
`srun --gpus=2 --gpu-bind=none` gave both tasks `CUDA_VISIBLE_DEVICES=1`
(one GPU, the same one), and `srun --gres=gpu:2` gave both `0,1` (jobs
25299262, 25299263). GPU UUIDs are
unique across hosts, so the key needs no host part, unlike
`hapiMyDeviceKey`.

**When the IPC path is not taken.** A handle that does not take the IPC
path keeps `kDataNetwork`, and its device puts and gets go through the
network (next section) where the target has a network path
(`deviceVia` returns `kViaNetwork`: a device region with an `rkey`, a
network with put with signal, and device operations here with
`allocationBase` and `allocationId`). The first such handle in a process
prints one notice (every build; every time under `+region_verbose`)
naming the first reason: no `+ipc` here, the owner without `+ipc`,
`+region_device_ipc off`, the slot or line not in the area, no handle, no
operations or no IPC members, the device not visible, or the failed open;
"go through the network: <reason>". The owner on another host is the
normal network path and prints nothing (`ownerOnThisHost`, from the CPU
topology; where that is not known, the notice is printed). Where the
network has no put with signal or no one-sided transfers, the device puts
and gets are staged through host memory (G3b, "Staging through host
memory" below), and the notice says so instead, with the network's reason;
where no path exists, they return `CMI_REGION_EUNSUPPORTED`, with nothing
issued, counted or in flight, and the notice says that.

**The mapping table** (`conv-region-device.cpp`): one `IpcMapping` per
(owner process, pid, owner's allocation base, handle bytes), reference
counted by the registrations that use it. The handle is part of the key: an
allocation freed and allocated again at the same address has another
handle, and an open mapping of the old one would reach the old memory
without any error (G0's E5). Two regions in one allocation share one
mapping, given equal handles (above). A failed open is not remembered: each registration tries its
own open once (`ipcTried`), and the launch-shape cause of E3 is caught
before any open by comparing device keys. Every call runs
under the attach table lock, which also keeps two PEs from opening one
handle at once (CUDA does not promise that two opens of one handle in one
process work); an attach that opens holds the lock for the open, 0.1 to 2.7
ms on Delta, and the release holds it for the close. G2 keeps both under the
lock (decision Q97, 2026-12-14); what that costs a batched attach of many
allocations, and an attach after each load-balancing step, is measured at
G5. `CmiRegionDeviceIpcMappings()` returns the table's size.

**Close.** A registration's mapping is released in `releaseMappings`, which
runs when its detach notice is built: from `oweNotice` when nothing is in
flight, else from `noticeHandler` after the last `operationDone`. Device
copies hold the registration's `outstanding` count from `beginRemote` to
`batchDone`, so the last release, and with it `ipcClose`, comes after every
copy through the mapping has completed and before the owner hears of the
detach (the order xpmem attachments follow, design 10.2 step 2); the
owner's destroy, which waits for the notice, frees the memory only after
that. A destroy with `CMI_DESTROY_DETACH_ALL` closes it the same way, once
the copies in flight have completed; a handle of that registration then
aborts in `beginRemote` before it reaches the mapping. Nothing is closed at
exit: the driver does that (CkChannel's `channel_exiting` guard has the
same reason).

**Issue and completion.** A peer copy goes through `deviceTransfer` with
`peer`: the region's generation is checked through the owner's area
(`peerSlot`), the counter through `peerLine` with the round check, QD counts
as for a host peer through shared memory (created only for a counter with an
action, and once per copy from issue to completion), and a put without a
counter is counted on the handle, so that the notice reports it. In
`batchDone`, a peer copy's region and counter are checked through the area;
each peer line receives one decrement of weight k per batch
(`contributePeerK`) and at most one push onto the owner PE's fired list,
which completes the round (design 5.3 (b)); each peer region slot's landed
count rises by its puts without a counter. Then the local counters, the
in-flight counts and `operationDone`, as within the process. Peer and
in-process copies share a batch.

**Ordering.** The completion is observed on the origin (the event query,
or HAPI's flag under Charm++) before the decrement, which is acq_rel; the
push releases, and the owner's take (`CmiRegionTakeFired`) acquires. G0's
E3 checked that a completion observed this way makes the copy's writes
visible to the owner's next device work: 120,000 copies of 1 MiB per launch
shape, on A100 and A40, with the flag and with the event. The events of
copies into another process's memory are recorded on the origin's stream
and device, from the native table's per-device pools, so nothing new is
needed there.

**A host region with a stream.** A put or get with a stream from a host
peer into a host region returns `CMI_REGION_EUNSUPPORTED`, through the
region arena or xpmem alike (decision Q94, 2026-12-14: no client needs it).
Within the owner's process it is a device put or get as above.

**Quiescence and rescale.** No message between processes is added: the data
goes through the mapping, the count through the counter line and the fired
list, and registrations, notices and detach requests are the existing
messages. A rescalable run refuses `+ipc`, so the IPC path never occurs in
one; `doc/internals/rescale.md` lists it among the sends the counts do not
cover.

### The network path

A device put or get to another process that has no IPC path goes through
the network, on another host and on the same host alike (then through the
NIC's loopback; G0's E1 ran that shape with no mismatch). The owner side is
the host put with signal's and the host RMA get's, unchanged; G3a adds no
active message.

**Registration of device regions.** `CmiRegionCreate` registers every host
region with the network in a run of several processes with one-sided
transfers (`g_useRma`). It registers a device region only where the
network also has put with signal (`g_usePutSignal`), whatever path its
transfers will take: an origin's path is known only at its attach. It
registers the memory at once, on the LCI device its rkey names (the owner
PE's; `comm_backend::tryGetRMR`), so a run with many device regions per PE
holds as many NIC registrations, and a refusal is known before any target
is made (below). `+nordma`, or a network without put
with signal (`+lci_no_put_signal`), avoids the registration: device
transfers to another process are then staged, and no transfer uses it.
Measuring the cost per re-created region (an owner's migration) is left to
the cluster runs.

**A registration the NIC refuses.** Where the network has put with signal,
a device region's memory, and a device source or get destination through
the network, must be registrable with the NIC (GPUDirect RDMA: the peermem
kernel module, or DMA-BUF). The NIC can refuse one, for example on a node
without peermem when DMA-BUF cannot be used. The refusals seen so far came
from software: EIO on Delta's A40 with cxi, where the buffer's GPU was not
the current one (`BufferDeviceScope` makes it current), and EFAULT on
Vista's GH200 with ibv (charm#4347), most likely because LCI's registration
cache asked for a range past the allocation (uiuc-hpc/lci#235 and
uiuc-hpc/lci#239 change that; not rerun on Vista yet). Transfers whose
registration is refused are staged through host memory instead (below):

- LCI throws `std::runtime_error` from `register_memory` when it refuses
  (uiuc-hpc/lci#251 makes that safe with LCI's registration cache).
  `getDeviceMR` (`comm_backend_lci.cpp`), the one place the LCI backend
  registers, catches it and returns the empty `lci::mr_t`, with LCI's
  message if asked; that device's slot of the `LazyMR` stays empty, so the
  next request tries again.
- The region layer asks where the path is chosen, on the requesting PE, for
  the one device the transfer uses:
  - `CmiRegionCreate` exports through `comm_backend::tryGetRMR`, which
    returns false instead of aborting. A region refused there, host or
    device memory, is deregistered and publishes no rkey (no
    `kTargetHasRkey`). Other processes then send its host puts and gets as
    messages (`putRemote`, `CmiGet`) and stage its device ones (`deviceVia`:
    "the network refused to register the owner's device memory").
  - `sourceAcquire` asks `comm_backend::ensureRegisteredFor(mr, rkey)` at
    every acquire, for the device the target's rkey names (the device
    `issueRputSignal` and `issueRget` post on); once registered that is one
    atomic load. Refused, it marks the cache entry `refused` (for the whole
    allocation, while the entry is cached), and this transfer and later ones
    from or into the allocation stage without asking again. A refused entry
    is evicted like any other and counts toward `+region_device_reg_cache`,
    and a later miss asks again: on a machine that refuses, with more live
    allocations per process than the cache holds, an evicted refused
    allocation costs one failed registration at its next use.
  - Each of the two sites prints one notice per process, with the region or
    allocation, LCI's message and a running count; `+region_verbose` prints
    every refusal.
- A transfer with no path through host memory aborts at the issue instead,
  on the requesting PE (`transferMR`): an export by `getRMR`
  (`CmiSetRdmaBufferInfo`, the Charm++ zero-copy API and `CkDeviceChannel`;
  a persistent channel) and a get, put or put with signal whose buffer's
  registration was refused. The message names the buffer, the LCI device,
  LCI's message, the combination (zero-copy x refused registration, P52)
  and the remedy, `+nordma`, which carries zero-copy transfers in messages.
  An active message whose buffer (the runtime's host memory) cannot be
  registered aborts naming message memory, with no remedy, and a message
  pool block that cannot be registered aborts at its allocation.
- Reconverse catches LCI's exceptions where it registers (`getDeviceMR`)
  and where it posts (`postOp`, `issueRputSignal`: LCI's own registration
  of a buffer passed without one), and turns the latter into an abort. An
  exception thrown inside `lci::progress` (for example when LCI registers a
  receive buffer itself) is not caught there; the `std::terminate` handler
  that `CmiInitCrashHandlers` installs (`backtrace.cpp`; on each PE thread
  under MSVC, which keeps one per thread; the previous handler comes back
  at `ConverseInteropFinalize`) turns it into a `CmiAbort` with its text
  (tests/backtrace, `backtrace-throw*`). Under MSVC an exception leaving a
  worker PE's thread function reaches the CRT's thread start, which is
  `noexcept` and calls `std::terminate` with no current exception, so the
  text would be lost; the thread function (`converseRunPeThreadWin`)
  catches it and makes the same `CmiAbort`. Its stack trace is then the
  catch's, without the frames of the throw.
- With `LCT_ABORT_ON_ASSERT=1` LCI aborts at the refusal instead of
  throwing, and none of this can run.
- LCI's ibv backend sets `use_dmabuf` to false for the whole network context
  when one DMA-BUF registration fails (no descriptor from
  `cuMemGetHandleForAddressRange`, or `ibv_reg_dmabuf_mr` fails), and uses
  `ibv_reg_mr` from then on, which needs peermem for device memory. Without
  peermem, every device registration after that is refused, also of buffers
  that DMA-BUF could register: regions, sources and destinations that need a
  new registration stage, and zero-copy device buffers abort. Registrations
  already made stay valid.

**Issue.** `putDeviceNetwork` (`conv-region.cpp`) first takes the source's
registration from the cache (`sourceAcquire`; device memory whose
allocation it cannot find returns `CMI_REGION_EUNSUPPORTED` before anything is counted),
then makes the checks and counts of `CmiPut`'s host path to another process (`beginRemote`, the
contribution for the notice, created for QD), adds created(1) for its batch
entry, raises the attachment's in-flight count, and calls `deviceIssue` with a 0-byte copy and
an entry of kind `kNetPut` whose `net` is the `PutCtx` (source, size,
offset, registration). `copyAsync` with 0 bytes copies nothing and returns
the stream's device, so the entry joins the PE's open batch on that stream
and device: one `onComplete` covers copies within the process, IPC copies
and network transfers on one stream. `getDeviceNetwork` does the same for a
get (`kNetGet`, a `GetCtx`), counted as `CmiGet`'s RMA get (created at the
call, processed in `getDone`) plus the entry. A 0-byte put is the put
message at the call and a 0-byte get completes at the call: nothing waits on
the stream, so `local` is decremented at the call, unlike a 0-byte device
copy within the process or through IPC, which completes with its batch.
The header names this exception.

**Completion.** `batchDone` issues each network entry first
(`deviceEntryDone`: `issueRputSignal` with the cached registration, to
the target's displacement, `rkey`, signal kind and value; or `issueRget` into
the destination), then processes the batch's QD count, so QD never sees the
transfer uncounted in between. Network entries skip the batch's
decrements, in-flight counts and `operationDone`: `putLocalDone` and
`getDone` do those at the network's local completion, and release the
registration. The registration's `outstanding` count therefore covers the
wait for the stream and the transfer, and a detach notice, or a destroy
with `CMI_DESTROY_DETACH_ALL`, waits for both. Because the batch's
completion is recorded at the end of the handler, the write also waits for
work the handler queued on the stream after the put (as a copy's decrement
does), and it is issued from the origin PE's scheduler: a long entry method
delays it. So work queued on the stream after the call runs before the
transfer: a later overwrite of a put's source is sent (the header's rule,
src is read until local's decrement, covers it on every path), and a later
reader of a get's destination sees the old bytes (the header says work
queued after `CmiGet` may not see the data until local's decrement).
Closing the batch at each network entry would not change that: the
transfer is still issued from the scheduler, so a later kernel would race
with the NIC instead of always preceding it. `stream_after` asserts each
path's order on the mock.

**Ordering.** The write carries the signal (LCI: a write with immediate
data, or, where the provider has none, as on cxi, a plain write with
delivery completion followed by a zero-length message); the owner's
`counterSignalHandler` decrements at poll time as for host memory. The data
is in device memory when the signal arrives; whether device work then sees
it is the flush's business (below). A put's local completion means only
that its source may be reused: LCI's write with immediate data asked for
delivery completion up to the pin f54e1d8 and does not since LCI #247, and
no region protocol relies on more (`putLocalDone` lowers the attachment's
in-flight count, which a detach waits for; the owner learns of the data
only from the signal). So `local` and `CmiAttachmentInFlight` can come
before the data has landed and before the owner has handled the signal: a
program, or a test, that wants the contribution counted waits for the
counter.

### Staging through host memory

Where the network has no one-sided transfers (`+nordma`, a backend without
them, as LCW), or no put with signal, a device put or get to another
process without the IPC path is staged through host memory,
in the existing put and get messages (decision Q99), instead of the ring of
pinned slots of the plan's section 5.4: no new protocol, the messages are
already counted for QD and for a rescale (`CmiSyncSendAndFree`), and the
path is for correctness, with three transfers and two host copies per
direction. `deviceVia` (`conv-region.cpp`) decides once per target, for
puts and gets alike (decision Q113): the network where it has put with
signal (so one-sided transfers too) and the origin's table has
`allocationBase` and `allocationId`; staging where the network has no put
with signal or no one-sided transfers; otherwise `CMI_REGION_EUNSUPPORTED`.
Gets are staged with puts because no production network has one-sided
gets without put with signal (LCW has neither; LCI has both wherever its
immediate data holds 16 bits), so the split would serve only
`+lci_no_put_signal`; this reverses G3a's per-direction notice (commit
b7aabea). Host gets stay on RMA there; only device paths change. Where
the network path exists, device memory whose allocation cannot be found
stays refused (decisions Q106, Q108), and is not staged around; a
registration the NIC refuses is (above). Staging does not depend on the size: a small device put
across hosts takes the network's write where it exists (decision P4: G0's
E1 measured 9.7-13.6 us one way up to 64 KiB for the device write, against
7-11 us for a host message plus two GPU copies).

**Put.** `putDeviceNetwork` with `staged` makes the checks and counts of
the network put (no registration), takes a pinned buffer, and calls
`deviceIssue` with the copy from `src` into it on the caller's stream and
an entry of kind `kStagedPut`. So the copy runs after the work queued on
the stream and before work queued later, as within the process: an
overwrite of `src` queued after the call does not reach the owner. At the
batch's completion (`deviceEntryDone`) the put message is made from the
buffer (`sendPutMessage`, as `putRemote`'s message), the buffer goes back,
and `putDone` decrements `local`, lowers the attachment's in-flight count
and ends the operation on its registration, as a put message at the call
does. The owner's `putDataHandler`, for a device region and more than 0
bytes, copies the message into a pinned buffer of its own, frees the
message, and issues the copy into the region on `runtimeStream(devId)` as
an entry of kind `kStagedArrival` (created for QD as every batch entry);
its completion decrements the counter, or counts the put landed in the
region's slot (`putLanded`, as for a host put message). A destroy waits for
it as for any put through the network: the landed counts rise at the
copy's completion. The data is in the region before the decrement the
firing acquires, and the copy's completion was observed, so no GPUDirect
flush runs (`contributeArrived` sets no bits). A 0-byte put is the message
at the call on both paths, and lands in the handler with no copy.

**Get.** `getDeviceNetwork` with `staged` counts as the network get and
waits on the stream the same way (an entry of kind `kStagedGet`, whose
completion sends the get request), so later work on the stream runs before
the read, as through the network. `getRequestHandler`, for a device region,
copies out of it into a pinned buffer on its runtime stream (`kStagedReply`)
and sends the reply at that copy's completion. `getReplyHandler` copies a
reply into device memory (`stageDst`, from `pointerDevice(dst)` at the
call) into a pinned buffer and then into `dst` on `runtimeStream` of dst's
device (`kStagedGetDone`), whose completion runs `getDone`; host memory is
copied in the handler, as for a host get. The caller's stream is not used
after the call, so it needs to exist only until the batch closes, as on
every other path.

**Pinned buffers.** The process keeps one pool (`stagingAcquire`,
`stagingRelease` in `conv-region-device.cpp`; exported to the layer above
as `CmiDeviceStagingAcquire` and `CmiDeviceStagingRelease`), shared by its
PEs under a lock (`allocPinned` and `freePinned` run outside it). Within
reconverse staging is the fallback path, but under Charm++'s
`+region_messages` every device transfer of an array element is staged
through this pool, twice per put (at the origin and at the owner), so there
the lock and the 64 MiB limit below are on a hot path. The pool is kept by
power-of-two size class from 4 KiB (decision Q109). A released
buffer is kept if the process's unused buffers, it included, stay within
64 MiB, with no option to change that; to make room, the unused buffers of
the other classes are freed, the class least recently taken or given back
first; a buffer that does not fit even then is freed (`freePinned`). So
idle pinned memory is at most 64 MiB per process. A workload allocates
and frees nothing once it has run a round if, summed over the size classes
it uses, each class's largest number of buffers in use at once fits in
64 MiB; this holds after a change of sizes or when another PE of the
process takes over (`staging_pool` checks both with two origin PEs of one
process). A workload that alternates between classes whose peaks together
exceed 64 MiB allocates and frees on each alternation, even when less is in
use at any one time. The pinned memory must be usable by every device of the process,
since a buffer one PE released may serve a copy of another PE's device:
the native table allocates it portable (`cudaHostAlloc` with
`cudaHostAllocPortable`, `hipHostMalloc` with `hipHostMallocPortable`).
One that needs more at once (for example three 24 MiB transfers, which take
three 32 MiB buffers), and every transfer above 64 MiB, allocates and frees
pinned memory each time, and `cudaFreeHost` synchronizes the device. There is no budget for buffers
in use: as with a put message, which holds its bytes in host memory too,
the application's puts in flight bound them. A staged transfer is one
Converse message (the put message, or the get's reply), so it holds at most
`INT_MAX` bytes less the message's header, about 2 GiB, as every put or get
to another process that travels as a message already does
(`checkPutMessageBytes`, `checkGetMessageBytes`). A larger staged device put
or get aborts with "split the put" or "split the get"; the application
splits such a transfer, and the runtime does not split a staged transfer
into several messages.

**Tables.** The native table's `allocPinned` is portable `cudaHostAlloc`
or `hipHostMalloc`; `runtimeStream` makes one non-blocking stream per PE and
device on first use, and its `copyAsync` returns that device for it (the
NULL-stream rule of CUDA before 12.8 does not apply). The mock's pinned
memory is `malloc` (not device memory), and its runtime streams are one
address per device, for which `copyAsync` returns that device. The three
staging members are required: `CmiRegionSetDeviceOps` aborts unless
every table has them (decision Q112), so every process can stage, and an
origin and an owner never disagree about it. The HAPI table at G5 must
supply them, also where the network has one-sided transfers, for example
`allocPinned` from `hapiMallocHost` (without HAPI's own pool, or the
memory is pooled twice), `freePinned` from `hapiFreeHost`, and a stream
of HAPI's per device as `runtimeStream`.

**Notices.** A process that reaches another process's device region
without the IPC path, and does not take the network, says once how they travel: "are staged through host memory (the
network has no one-sided transfers)" or "(the network has no put with
signal)", "(the network refused to register the owner's device memory)",
or the refusal. `+region_verbose` prints one line per
direction the first time each staged path is used.

### The registration cache

The network registration of a device source (a get's destination) is kept
per process, keyed by the allocation (`SourceReg` in
`conv-region-device.cpp`, under its own mutex): {base, size, allocation id,
`mr`, in flight, last use}. `sourceAcquire`, at the `CmiPut` or `CmiGet`
call, asks `allocationId` for the pointer (one driver call), finds the entry
whose range holds it, and uses it if the id matches and the transfer lies
within the entry's range; an entry whose id differs (the allocation was
freed and another made at that address) leaves the table. A miss asks
`allocationBase` for the allocation, drops the entries over its range
(freed allocations), registers the whole allocation (`registerMemory`;
LCI registers lazily, per LCI device), and inserts it. After the mutex,
`ensureRegisteredFor` registers it on the device the transfer uses; an
allocation the network refuses is marked `refused` and its transfers stage
(see "A registration the NIC refuses"). Beyond `+region_device_reg_cache` entries (default
1024) the least recently used one with nothing in flight leaves the table.
An entry leaves the table only with nothing in flight, and the lookup that
removes it deregisters it after releasing the mutex: on a PE, never inside
a network completion. An entry of a freed allocation with transfers in
flight aborts: the header requires a device put's source and a device
get's destination to stay allocated until local's decrement, or, without
local, until `CmiAttachmentInFlight(a)` is 0; `sourceRelease` runs before
that decrement and before the attachment's in-flight count drops, in both
completions, so in flight means the rule was broken (detected only when
the address has been reused meanwhile). A transfer whose id matches but
whose range runs past the allocation keeps the entry. Where no registration can be obtained (`allocationId` or
`allocationBase` fails, or the range runs past the allocation),
`sourceAcquire` asks `pointerDevice`: host memory gets `MR_NULL` and the
backend registers it for the transfer, as for host puts; device memory is
refused, and `CmiPut` or `CmiGet` returns `CMI_REGION_EUNSUPPORTED` before
anything is counted, with one notice per process. Passed on as `MR_NULL`,
device memory would reach LCI as host memory, and a transfer up to its
buffer-copy size would be copied by the CPU from the device pointer. A
table without `allocationBase` or `allocationId` has no network path at
all (`deviceVia`), so its probes and the attach notice say so.
Pinned host memory goes through the same lookup, and whether it is cached
depends on the table's `allocationBase`. Under CUDA, `CmiDeviceOpsNative`'s
returns -1 for anything but `cudaMemoryTypeDevice`, so pinned host memory
misses, `pointerDevice` reports host memory, and it goes as `MR_NULL`,
registered by the backend for the transfer as a host put's source is; under
HIP the answer is `hipMemGetAddressRange`'s. A table whose `allocationBase`
answers for pinned host memory gets it cached like device memory.
Without the id check a freed and reused allocation would be written
through a stale registration; its cost per put is measured in the cluster
run (risk R2). A source put to many targets registers once (decision
Q100).

### The GPUDirect flush

A NIC write into GPU memory is not ordered with later device work unless
the GPU reports `cudaGPUDirectRDMAWritesOrderingOwner` or more, which G0's
E2 found on no A100 or A40 (design 8.4). The flush runs on the owner PE,
at the calls through which the owner learns that network writes into a
device region have landed. Device work issued on the owner PE sees the data
of such a write after any one of these, and not otherwise:

- the firing of the counter the write named, before its action;
- for a counter with no action, a `CmiCounterValue` that returns 0 or less;
- a `CmiCounterLanded` of the counter the write named, or, for a put
  without a counter, a `CmiRegionLandedUncounted` of the region, whose
  count includes the write;
- `CmiCounterMove` of the counter the write named;
- the destroy of the region, before its done callback.

Each of these flushes only what the network wrote through the counter or
region it names. A `CmiSignal` from another process arrives as a message or
an active message, writes no device memory, and sets no bit: the firing of
a counter that only signals fed flushes nothing, so device work does not see
a put without a counter after the firing of a counter that the origin
signalled after that put. The mechanism:

- `CounterLine::devMask` holds a bit per device (`devBit`; bit 31 means
  every device) of the device regions in targets naming the counter, set by
  the owner PE in `CmiTargetMake` before the target leaves, where the table
  has `flushRemoteWrites`.
  `devPending` holds the bits of writes that arrived and were not flushed.
  `newCounter` resets both.
- At a network arrival, `counterSignalHandler` ORs `devMask` into
  `devPending` (a release `fetch_or`; one relaxed load on the host path)
  before the decrement. A device get with a local counter sets the
  destination's bit on `local`'s line in `getDone`, before its decrement.
  The decrement (acq_rel) and the firing's queue order the bits before the
  firing.
- `fireHandler`, once the counter is live and before `runAction`, loads
  `devPending` (relaxed; a host counter's firing stops there) and, when it
  is not 0, exchanges it with 0 (acquire) and calls `flushRemoteWrites`
  once per set bit (`flushPending`). A counter with no action is flushed
  in `CmiCounterValue` when it returns at most 0 with bits set: such a
  counter is read on its owner PE before device work uses the data (the
  header says so, and the call aborts on another PE). `CmiCounterLanded`
  calls `flushPending` after its acquire load of the word, whatever the
  counter's action: the word it read is at or after the decrement of every
  contribution it counts, each arrival set its bits before that decrement,
  so the bits of every counted network write are in `devPending` or were
  taken by an earlier flush on this PE that came after their arrival.
- Contributions through IPC copies and copies within the process set
  nothing: their completion is an observed copy (G2's ordering argument).
  A get without `local` is never flushed (`getDone` sets a bit only on
  `local`'s line), so a caller that learns of its completion from
  `CmiAttachmentInFlight` or a detach callback may read stale device data;
  the header says so. Flushing when the in-flight count drops to 0 is left
  for the origin's migration (G5).
  A put without a counter sets no counter's bit. Its region slot's `flush`
  word holds `kSlotDevice` for a device region where the table has
  `flushRemoteWrites` (set by the owner PE at `CmiRegionCreate`, as
  `CmiTargetMake` sets `devMask`) and `kSlotFlushPending`, which `regionSignalHandler`
  sets (a release `fetch_or`) before it raises the slot's landed count.
  `CmiRegionLandedUncounted` loads the count (acquire), then, if the flag
  is set, clears it (`fetch_and`) and calls `flushRemoteWrites` for the
  region's device. A count that includes a network put was raised after
  that put set the flag, so the load of the flag sees it, unless an earlier
  call on this PE cleared it, and that call's flush came after the put's
  arrival. The flag is cleared before the flush, so a put that arrives
  during the flush sets it again for the next call. A host region's slot
  has no `kSlotDevice`, and its arrivals add only a relaxed load.
- Where no firing follows: `CmiCounterMove` runs `flushPending` before it
  copies the state (a round handed over partly filled: the migrated
  object's data is read before the new counter fires), and `completeRegion`
  runs `flushRemoteWrites` for a device region with a network registration
  before its done callback (puts without a counter, and writes that landed
  after a move). A move alone does not cover writes that land after it:
  Move requires only that the paired regions are not live, so it can run
  before the region's destroy has completed.
- The flush runs on LCI's emulated put with signal too, although its
  delivery-complete write may already make the data visible (decision Q101).
  A table with no `flushRemoteWrites` sets no bits; a measurement of the
  flush's cost installs a table that forwards to the native one without it
  (the test's `no_flush`).

**Tests.** `tests/region_device_mixed` runs every case under the mock in
CTest: one process; two processes with `+ipc`; two without it (`_net_2proc`:
the network path), with `+lci_put_signal_emulate`, `+randomized_msgq` and
`no_flush` (a table with no `flushRemoteWrites`); three processes with `+ipc` where one process's
opens fail (IPC and network contributions into one counter); the notices
by each cause; and `+nordma` (every case, `expect=staged`; `mixed` also
with `+randomized_msgq`) and
`+lci_no_put_signal` (both staged, the device regions not registered with
the network), where device transfers to another process are staged through
host memory. `+region_test_refuse_device_reg N` (error-checking builds)
makes the LCI backend refuse device memory in process N, or every process
for -1, through the path a real refusal takes (`getDeviceMR` catches a
`std::runtime_error`, whose text is as long as LCI's and has its cause at the
end, so the tests' patterns fail if a buffer cuts it): the `_refuse_origins_` entries refuse the origins'
sources and get destinations (staged; `regcache` counts one notice for its
five allocations, and `regcache_refuse_evict` one with a cache of 2, whose
evicted refused entry is asked again), the `_refuse_owner_` and
`_refuse_all_` ones the owner's regions (no remote key; staged; one notice
for `mixed`'s two regions), `mixed_refuse_one_3proc` process 2 of 3 (staged
there, the network from process 1), and `refused_rdma` the abort of a
`CmiSetRdmaBufferInfo` of refused device memory. `regcache_refuse_verbose`
counts five refusals under `+region_verbose`, one per allocation;
`mixed_refuse_shared` has both PEs of the refused process put from one
allocation at once, and expects one count. With `+lci_ndevices 2` and
`+region_test_refuse_lci_device D`, `mixed_refuse_dev1` refuses only the
device the origin's thread uses (network) and `mixed_refuse_dev0` only the
owner's export device, which the origin posts on (staged).
`+region_test_refuse_region_reg N` refuses only `CmiRegionCreate`'s
registration in process N, host memory included:
`region_counter_mixed_mixed_refuse_region_2proc` and `_get_refuse_region_`
check that host puts and gets then travel as messages. `refused_real` gives
`CmiSetRdmaBufferInfo` a page mapped with no access, without the hook: a
provider that pins memory (ibv) refuses it and the abort carries LCI's own
message; tcp registers it, and the entry is skipped. Its forwarding
table counts `flushRemoteWrites`, `allocationBase` (the cache's misses),
and the copies into and out of the pinned buffers it allocated: since the
mock's device memory is host memory, a put message copied straight into
the region would pass every byte check, so each staged run checks at the
end that one copy into a pinned buffer at each origin matches one out of
one at the owner per staged put (and the reverse for gets), that at least
one happened, and that runs on other paths made none. `staging_pool` has two
origin PEs of one process take turns putting three pieces from one handler
(24 MiB, then 12 MiB) and checks each process's pinned allocations and
frees after every round: one buffer of three freed at 64 MiB kept, the
other PE reusing the two kept, and the size change freeing them.
`region_device_local`'s `no_stage_members` checks the install's abort for
a table without `runtimeStream`. `sequence` writes the origin's
source on the put's own stream (a kernel, or the mock's queued copy), so a
network put that did not wait for the stream would carry old data.
`noreg` makes the forwarding table's `allocationId` fail and its
`allocationBase` end the allocation early, and checks that the network
refuses those device sources and destinations while the other paths take
them; `no_reg_ops` (a table without the network members) checks the
fallback and its notice. `freed_in_flight` frees a device source while its
put through the network is in flight, allocates over its address and puts
again: the CTest entry matches the cache's abort. The entries that use the
network's one-sided transfers between processes are registered only in a
build with LCI (LCW has none). With
`native`, and with a kernel check in CUDA and HIP builds
(`check_kernel.cu`), the cases run on GPUs by hand; the Delta runs and the
Frontier recipe are in the G2 and G3 pull requests. The recipe includes
`region_device_mixed two_regions native +ipc expect=ipc`, 2 processes on one
node with GPU binding: on HIP its owner-side comparison of the two targets'
`devHandle` bytes is the check that failed before `nativeIpcGetHandle`
zeroed the handle.

## The region arena

With `+ipc` and a host peer, `CmiRegionAlloc` takes its memory from the
process's region arena, a POSIX shared-memory object `/cmi<pid>n<node>r` made at the
first allocation, of `+region_arena_bytes` of address space (256 MiB by
default; pages are allocated when touched; 0 for no arena). Allocations are
page-aligned, first fit from a free list kept in the owner's own memory
(offsets and lengths, merged with their neighbours when freed), under the
module's lock, since `CmiRegionAlloc` is a setup call. On Linux an
allocation's range is reserved with `posix_fallocate` when it is handed out,
for the reason given for the counter area, and the header page when the
arena is made; reserving the whole arena at creation would take
`+region_arena_bytes` of `/dev/shm` from every process with `+ipc`, whether
or not it calls `CmiRegionAlloc`. Memory goes back when the region's destroy
completes; its pages stay allocated in the object for the next allocation
there, so the object's memory (on Linux, `/dev/shm`'s) stays at the arena's
peak use until the process exits, and after an abort until someone removes
the name. Freed pages are not returned to the system (`fallocate` with
`FALLOC_FL_PUNCH_HOLE`, or `madvise(MADV_REMOVE)`, would). An allocation that does not fit, or whose range cannot be reserved
(ENOSPC: `/dev/shm` is full), or any when the arena could not be made, is
ordinary memory, as without `+ipc`, with a notice the first time; host peers
then use the network.
This is not the IPC message segment either, for the same capacity reason as
the counter area (an earlier version of design 3.2 proposed the segment).

The arena's header records the owner's own address of the object, so a peer
finds a piece at `pieceAddr - ownerBase` in its own mapping; the target needs
no other field. A peer maps the arena, by name, the first time it attaches to
a target with `kTargetInArena`, as it maps the counter area, and uses the
arena for a piece only if the piece lies in the arena's data, past its
header page. Arena regions
are still registered with the network per region, as in any job of several
processes, for origins on other hosts.

## xpmem attachments

In `+ipcmode xpmem` (every process of the host runs with the same flags), a
host peer attaching to a target whose region is not in the arena, user memory
from `CmiRegionCreate`, attaches the pages of the piece,
`[pieceAddr, pieceAddr + pieceBytes)` rounded out to pages, with
`xpmem_attach`, through the access id of the segment the IPC pool exported
for the owner, which exports the owner's whole address space
(`CmiIpcXpmemAttach` in cmishmem.cpp; the IPC manager's maps have a lock,
since any PE may now use them). Each handle has its own attachment. Its puts
and gets copy through it; a put decrements the counter's line through the
area, as for the arena.

The attachment goes before the process's detach notice is sent: on
`CmiDetachTarget(s)` the handle's own, and on the owner's detach request
(`CMI_DESTROY_DETACH_ALL`, or a registration of a destroyed generation) every
handle's of the registration, once its operations in flight are done
(`releaseMappings` where the notice is sent). A copy through an attachment is
such an operation, as every host peer's transfer through shared memory is:
it adds itself to the registration's in-flight count and then reads the
registration's state, and the detach request sets the state and then sets
the notice's pending bit on the same count, all four seq_cst. Either the
copy is counted before the detach looks, and the detach waits for it, and
so does the release of the attachment, or the copy sees the state and
aborts, in every build ("the owner ... destroyed this target's region and
detached this process"), without touching the attachment. The handle keeps
its xpmem path after the detach, so that a later put or get aborts (on that
state, or on the detached marker of a handle the origin detached) rather
than go to the network. Without xpmem (shm mode, or a build without
`RECONVERSE_ENABLE_XPMEM`), user regions keep the network path (design 6:
"put through the NIC"), and all of this compiles away. No CTest entry runs
the xpmem path: that needs a Linux node with the xpmem kernel module and a
build with xpmem (for example `mixed +ipc +ipcmode xpmem +region_verbose`,
whose lines then say "through xpmem").

## Lifetime of the shared-memory objects

The names carry the process number as well as the pid, as the IPC pool's
segments do (`cmi_pid<pid>_node<node>_shared_`): the processes of one job
can run in separate PID namespaces that share `/dev/shm` (per-rank
containers on one IPC namespace), where two of them can have the same pid.
Both headers record the maker's pid and process number, and a peer that
opens an object checks them against the target's (`ownerPid`,
`ownerNode`); on a mismatch it does not use
the object, prints a notice once in every build, and reaches that process
through the network. Two jobs that share `/dev/shm` and whose processes have
the same pid and process number still collide, as the pool's segments do.
macOS limits a name to 31 characters; these have at most 26.

The owner unlinks `/cmi<pid>n<node>c` and `/cmi<pid>n<node>r` at exit (an
`atexit` function, the way the IPC pool's destructor unlinks its segments in
cmishm.cpp). It first clears `CmiRegionFiredHeads`, which every scheduler
loop reads, and it unmaps nothing: the kernel unmaps at exit, and an `exit()`
called from one PE while the others still run (a user's, not `ConverseExit`,
which parks the other ranks first) would otherwise leave them faulting in a
mapping removed under them. A run that aborts, or is killed, leaves the
names behind, as it leaves the pool's segments: on Linux they are files in
`/dev/shm`, and on macOS they last until a reboot. A later process with the
same pid and process number removes a name it finds when it creates its
own. Peers' mappings stay valid after the owner unlinks, until their process
exits; xpmem attachments go when their process exits.

## The paths to another process

Through shared memory, for a host peer (above), the copy and the decrement
run in the origin's thread. It is a transfer to another process for the
owner's detach request, counted in flight as the network's are (see
"Attachments and the attach protocol"): the peer increments the
registration's `outstanding` and checks its state, checks the region's
generation in its slot through the area (puts and gets) and the counter's
line (puts with a counter and signals), counts the contribution on the
attachment, reports QD as within a process, copies, decrements
(`contributePeer()`), and ends the transfer. Through the network, only the
decrement, and the push of the counter's message, run where the network is
polled (W7): on whichever PE thread of the owner's process holds the
device.

| call | how | at the owner |
|---|---|---|
| `CmiPut` | a put with signal (`comm_backend::issueRputSignal`) into the region's registration, at the piece's displacement plus the offset | the signal's handler finds the counter by (PE, index) and calls `contribute()`; for a target with no counter, it counts the region slot's landed put |
| `CmiPut`, otherwise | one message carrying the data, sent to the owner PE | its handler, in the scheduler, copies the data into the piece and contributes, or counts the landed put |
| `CmiSignal` | an active message (`comm_backend::issueAm`) | its handler, at poll time, checks the counter's generation and contributes |
| `CmiSignal`, where the backend takes one active-message handler (LCW) | a Converse message to the owner PE | its handler, in the scheduler, does the same |
| `CmiGet` | `comm_backend::issueRget` from the owner's address | nothing; the reader's completion decrements `local` |
| `CmiGet`, without one-sided support | a request to the owner PE | its handler copies the piece into the reply; the reply's handler copies it into the destination |

In a rescalable run, `CmiSignal`'s active message is counted on send and on
arrival (`CmiRescaleCountAmSent`, `CmiRescaleCountAmArrived` in
`signalAmHandler`) for the rescale point; see
[rescale.md, "Message counts"](rescale.md#message-counts).

The two put-with-signal kinds, "counter" (the signal is a counter index) and
"region" (the signal is a region slot), are registered with the backend
(`comm_backend::registerPutSignalKind`) at start-up, before the PE threads
start, the same kinds in the same order in every process. Converse's own
kinds (`CmiRegisterRputSignalKind`) take the backend's numbers too, so the two
do not collide. A put with signal reaches a given PE's counters because the
backend gives each (kind, local rank) its own remote completion; the 16-bit
signal then names one of that PE's 65536 counters or regions (5.5).

**Which way a put goes.** A put travels in a message where the backend has no
put with signal (`+nordma`, `+lci_no_put_signal`, a backend without it), for
zero bytes, and for any put of at most `+put_message_max_bytes`. That
threshold exists for networks where LCI emulates the put with signal (cxi
without native `fi_writedata`): there each signalled write waits for its
delivery completion before LCI sends the signal in a message, about one round
trip more, so a put that fits one eager message is quicker as that message.
Its default is 0 where the put with signal is one network operation
(`comm_backend::isPutSignalNative()`), and, where it is emulated, the most
data whose message fits one eager send: the backend's eager limit
(`comm_backend::getMaxEagerBytes()`, LCI's buffer-copy size) less the
72-byte `PutDataMsg` header, 8044 bytes for LCI's 8116. On Delta (cxi,
emulated) a put with signal took 8.8-9.1 us one way from 8 B to 1 KiB
against 3.5-3.9 us for a message, and the two met at 8 KiB (9.6 and 9.7
us). `CmiRegionPutMessageMaxBytes()` returns the value in use, or SIZE_MAX
where every put to another process is a message. `+region_verbose` prints,
once per process and way, how a put went, and for a message its size and
whether it fits the eager limit (the comparison `issueAm` makes).

**Source completion.** Within a process, and for a put in a message, the
source may be reused when `CmiPut` returns, and `local` is decremented then.
For a put with signal, `local` is decremented by the backend's local
completion: inside `CmiPut` for a put LCI copies into a packet (up to its
buffer-copy size), at poll time otherwise. A local counter is not
count-checked: a completion that arrives before its re-arm is no readiness
error and counts toward its next round.

**Transfers in flight per attachment.** Each attachment counts its own
transfers that complete after their call returns (`inFlight`, on the
attachment's cache line beside its contribution count). A put with signal
raises it before `issueRputSignal`, and its local completion
(`putLocalDone`) lowers it; a get from another process, one-sided or a
request and a reply, raises it before the issue, and `getDone` lowers it.
Each completion lowers the count with release after its decrement of the
local counter, and `CmiAttachmentInFlight` reads it with acquire, so a PE
that reads 0 also sees every local-counter decrement of those transfers.
Nothing else counts: a transfer within the owner's process, a host peer's
through shared memory, and a put or signal that a message carries are
complete when the call returns. A transfer the backend completes inside the
issue runs its completion there, so the count is back to 0 when the call
returns: a put LCI copies into a packet, and on Anvil even 1 MiB gets with
LCI's ofi backend between two processes of one node, where libfabric picks
its shared-memory provider. The count is the attachment's, not the
registration's `outstanding`, which every attachment of the process to the
region shares and which a notice waits for: Charm++ will defer the migration
of an origin object only for that object's own transfers (design 10.3; its
attachments are its own), and look again every 50 us.

## Attachments and the attach protocol

The attachments of one process to one region (or, for a counter-only target,
one counter) of one generation share a registration, a `CmiAttachRec` in the
process's attachment table, keyed by owner process, owner PE, kind, slot and
generation. Each `CmiAttachTarget` returns an attachment holding a copy of
the target and a reference to the registration. A detached attachment is
marked detached and goes to the end of a FIFO; it is never freed, so that
the check of an attachment detached already reads memory that is still the
runtime's. An attach takes the oldest one only once more than 4096 wait, and
allocates a new one otherwise; an oldest one whose last attachment still has
a transfer in flight goes to the end of the FIFO instead, since its
completion will lower the count of whichever attachment holds the handle. A put, get, signal or detach through a
detached attachment therefore aborts ("the attachment was detached
already") until 4096 later detaches in the process have passed; after that
the handle may belong to a later attachment, and a stale use is not caught.

Messages, all sent urgent (`CmiSyncSendAndFreeUrgent`) so that they do not
wait behind application work:

| message | when | from, to |
|---|---|---|
| registration | the first attachment of a process to an object | origin process to owner PE |
| detach notice | the last attachment of a process is detached, or the owner asked | origin process to owner PE |
| detach request | a registration for a destroyed generation, or a destroy with `CMI_DESTROY_DETACH_ALL` | owner PE to the origin process's first PE |
| detach reply | a notice that carries a reply token has been applied, or dropped | owner PE to the origin process (a node-level send, not urgent) |

Registrations and notices are batched: one message carries every entry for
one owner process, goes to the first entry's PE, and that PE forwards the
other PEs' entries to them. `CmiAttachTargets` and `CmiDetachTargets` send
one message per owner process this way.

A detach notice carries what the process contributed through the
registration (design 10.2): per counter, the contributions through every
attachment (each attachment counts its own), and, when the owner is in
another process, the puts without a counter. The notice waits for the
registration's transfers to another process to complete locally. Their
count (`outstanding`) and a pending bit share one atomic: the detach sets
the bit, and the completion that brings the count to zero with the bit set
is the only one that sees that value, so it alone queues the notice on the
PE that owes it. It reads that PE and the notice message only after its
decrement, and only when it sees that value: the detach sets both before
it sets the bit, and until the notice has been sent the registration is
not freed. A completion that sees any other value does not touch the
registration again.

Every transfer to another process is counted: a put with signal or a get
until its local completion, a put or signal that a message carries until
just after the send (by then its contribution is in the attachment's count
that the notice reports). A transfer increments `outstanding` and then
loads the registration's state; the owner's detach request stores
`DetachedByOwner` and then sets the pending bit; all four are seq_cst.
Either the transfer is counted before the detach looks, and the notice
waits for it, or the transfer sees the state and aborts, in every build,
without issuing anything. No transfer is therefore counted after its
notice has been sent, and no completion can queue the notice twice.

### Detach callbacks

`CmiDetachTarget(a, done, arg)` and `CmiDetachTargets(a, n, done, arg)` with
`done` not NULL create one `DetachWait` (the calling PE's rank, `done`,
`arg`, and `remaining`, a count under the table lock). In the locked loop of
the detach, before the registration's reference count is decremented, the
wait is appended to the registration's `waits` list if the registration is
still in the table (its notice is not built yet) and the wait is not
already the list's last entry (a batch can name one registration twice, as
two attachments of one target do); each append increments `remaining`.
A registration the owner ended (detach request) is out of the table, its
notice already built or sent, and is not waited for. If `remaining` is 0
when the loop ends, still under the lock, `done` is queued on the calling PE
at once (`postDone`); otherwise the reply that brings `remaining` to 0
queues `done` and frees the wait, and the detach does not touch it again.

When a notice entry is built (in `oweNotice` when it is sent at once, in
the notice message's handler when it waited for transfers in flight), the
registration's waits move into a `ReplyToken` allocated on the heap, and the
entry's `replyToken` field carries the token's address (0 when none wait,
and in every registration). The token is not part of the registration,
which is freed once the notice is sent and its last attachment is gone.

The owner PE answers a notice with a nonzero token by a detach reply to the
origin process (`fromNode` of the attach message, which a forward within
the owner's process keeps): in `applyAttach` after applying the notice and
trying to complete the destroys it may finish, a notice that arrives before
its registration (balance -1) included, and also when it drops a notice
because its object's generation was destroyed. The reply's handler, on
whichever PE of the origin process takes it from the node queue, decrements
`remaining` of every wait in the token under the table lock, queues `done`
on the wait's PE (`postDoneOn`, the message that runs a destroy's `done`)
for each that reaches 0, frees those waits and the token. QD does not count
replies. With `done` NULL nothing of this happens: the entry's token is 0
and no reply is sent; the put, get and signal paths do not look at waits.

## Destroy

The owner keeps, per object, a balance per origin process: registrations
minus notices. The balances do not rely on the order in which a process's
registration and notice arrive: a notice that arrives first leaves the
balance at -1 until its registration does. A destroy (`CmiRegionDestroy`,
`CmiCounterDestroy`) marks the object and completes once

- every balance is 0;
- every contribution the notices report has landed: for a counter, its
  `sumArmed - word` has reached `expected`, the contributions its notices
  report plus those the owner made with `CmiCounterContribute`; for a
  region, its landed count has reached the puts without a counter its
  notices report, and each counter paired with it has reached its count;
- for a counter, every region it was paired with has completed its destroy,
  since origins attached to those regions may still decrement it.

Contributions through the network land at poll time, on threads that know
nothing of the destroy, so a destroy that waits only for them looks again on
a timer (`CcdCallFnAfter`, 50 us). A host peer's contribution through shared
memory has landed when its call returns, before the process's notice can be
sent; its puts without a counter count in the region slot's landed count in
the area, which the owner compares with the notices as it does the
network's. A destroy still waiting after 30 seconds
(`+region_destroy_report_s`) prints one line to stderr, once, in every
build, naming the object, its owner PE and what it waits for: processes
that have not detached, contributions that have not landed, or, for a
counter, regions it was paired with that are not destroyed.

The owner can wait only for the processes it knows. A registration still
on its way when the destroy is called is not among them, and messages are
not ordered, so a destroy is safe only once nothing of an unknown origin
can be in flight. That holds in two ways:

- the destroy follows the firing of a round that every origin's puts
  counted toward: every contribution of that round has landed, registered
  or not (design 10.1, 10.2 step 1);
- every origin detached with a done callback and the destroy follows the
  messages the origins sent from their callbacks. A callback runs only
  after the owner applied the notice, so the owner has counted the
  registration too: a notice applied first left the balance at -1, which
  the destroy waits to see return to 0. The destroy then waits for every
  contribution the notice reported.

The second way is what puts without a counter, which have no firing to wait
for, and a counter (or its region) destroyed before its last round fired
need. For an application that uses neither, an application message from an
origin ("I am done"), sent without the callback, is not a sign that its
puts have landed: it can overtake the origin's registration and notice, the
destroy then completes without waiting for that origin, and its puts land
in memory that is deregistered and may be freed (a late put with signal
into a reused counter index decrements the new counter). The header says
so in `CmiRegionDestroy` and `CmiCounterDestroy`.

The urgent queue does not close the gap even within one process: the
default scheduler looks at it before the thread queue, but a registration
and an application message pushed between those two looks are taken in
the other order. region_counter_local's destroy_order case destroys on an
application message and counts how often the destroy completed before the
registration was handled (1 to 9 of 50 rounds with the default scheduler
on a laptop, 0 to 2 with `+randomized_msgq`). Its done_order cases show
both sides under `+region_test_registration_delay 20` (error-checking
builds: each registration an origin process sends waits 20 ms, and a
notice sent meanwhile waits behind it unless `+region_test_notice_first`):
with "done" sent right after the detach, 20 of 20 destroys complete before
the registration is sent; with "done" sent from the detach callback, none
do, with or without the notice first. Where a test needs the registration
in first and does not use the callback, it waits one more pass through its
own queue after the message that follows the registration (teardown), and
skips the check under `+randomized_msgq`.

The landed counts are exact for a counter paired with the one region being
destroyed: every contribution to it came through that region or from the
owner's `CmiCounterContribute`, which `expected` counts as well. A counter
that also serves another region still in use, or a target with no region,
counts their contributions too, which can make up for a put of this region
still in flight; so do the local completions of a counter that is also
passed as CmiPut's or CmiGet's `local`, which no notice reports. For those
cases the application follows the shared-counter rule (design 10.2):
destroy the region only after the action of the last round that a put into
the region counted toward has started. The firing means every contribution
of the round, this region's among them, has landed. The action has to have
started as well: the round fires when its message is queued (design 4.2),
and an action that runs after the region's destroy has completed, on a
counter that stays live, reads freed memory. Rule (1) in the header says
the same for a region with its own counter.

For example, a stencil block receiving 6 ghost faces from 6 neighbors, with
one counter of N = 6:

- if the faces are pieces of one allocation, that is one region, which the
  rule does not concern;
- if they are 6 separately allocated buffers, that is 6 regions sharing the
  counter. When one neighbor changes, the owner destroys that face's region
  in the code that runs after the step's 6 faces have arrived (the counter's
  action, or later), not right after sending its own faces: until the
  counter fires, the other 5 faces' contributions can carry the landed count
  past what the old neighbor reported, the destroy completes, and the old
  neighbor's last face can land in memory the application has freed.

Completion frees the slot or index (with a new generation), deregisters the
region, frees runtime-allocated memory, and queues a message that runs
`done(arg)` on the owner PE. A counter destroyed while its message is
queued, or about to be (its round fired and its action has not started),
withholds its index until the message's handler has run, so that no later
counter there queues the message twice; "about to be" includes a host peer's
push still to be made or taken from the fired list (see "Firing from a host
peer"). An origin the owner had not heard of when the destroy completed is
safe to ignore only under the rule above.

**Late registrations and notices.** A registration or notice names its
object by owner PE, slot (or index) and generation, and `applyAttach` looks
the object up by all three. One that arrives after the object's destroy
completed finds the slot empty, or holding a later object with a later
generation, and is not applied:

- a registration is answered with a detach request, which ends the
  registration in the origin process, or finds it gone if the process has
  detached meanwhile;
- a notice is dropped, and answered with a detach reply if it carries a
  reply token.

Nothing of either reaches the object that took the slot or index: its
balances and expected counts start empty, and the counts any notice
carries reach a counter only if its index and generation match. In Charm++
such messages can come from a process that an origin object has left,
after the owner's destroy, or after a migration ended the region (its
destroy) or the counter (`CmiCounterMove`, below) (design 10.1); the same
lookup drops them. The late_registration cases of
region_counter_local and region_counter_mixed test both kinds under
`+region_test_registration_delay`: a new region and counter take the old
slot and index, and their destroys must complete at once.

A region's destroy can complete after the program has freed the memory it
gave `CmiRegionCreate`. In Charm++ that happens when a migrated element's
buffer is freed once the element has been packed, while the old region's
destroy still waits for a notice. Completion touches none of that memory: it
hands the network the registration handle to deregister
(`comm_backend::deregisterMemory`, which does not read or write the memory;
with verbs the registration keeps the pages pinned until then), and it frees
only memory from `CmiRegionAlloc`. No transfer lands in the memory by then if
every transfer the program's origins reported has landed (the landed counts
above), and a host peer releases its xpmem attachment of the pages before it
sends its notice.

A counter destroyed in a partly filled round, or whose last round fired and
has not run, reports its unconsumed contributions to the QD hook as
processed: `sumArmed - word - sumStarted`.

In the origin process, a detach request marks the registration
`DetachedByOwner`, removes it from the table and sends the notice once its
transfers in flight have completed. Attachments that still refer to it stay
valid memory, and a put, get or signal through them aborts in every build:
to another process by the ordering above, within the owner's process by a
load of the state before the copy (a destroy that completes between that
load and the copy is the application's error and is not caught).

## Error checks

`CMI_REGION_CHECKS` comes from the CMake option `RECONVERSE_ERROR_CHECKING`:
`AUTO` (the default) turns it on where `CMK_OPTIMIZE` is 0 (a standalone Debug
build, a Charm++ build without `--with-production`), decided at every
configure; `ON` or `OFF` overrides it. It adds:

- the count check: a contribution to a target's counter that finds
  `old < k` arrived after its round fired and before the re-arm. At the
  owner it runs where the contribution lands, so a remote origin's early put
  aborts the owner's process;
- the same count check on `CmiCounterContribute`, for a counter that has
  been named in a `CmiTargetMake` (see "Owner-side contributions");
- the round check, for counters created with `CMI_COUNTER_CHECK_ROUNDS`, within
  a process: the k-th contribution through one attachment aborts unless the
  owner has armed at least k rounds (`armedRounds`), which catches a later
  round's contribution counted in place of a missing one. It assumes each
  attachment contributes once per round. Across processes there is none: the
  signal names no origin and no round.

A host peer's contributions through the counter area are checked in the
peer: the stale-target check, the count check and the round check read only
the line, so they work as within a process, and a readiness abort there names
the owner PE from the target; its puts and gets through shared memory also
check the region's generation in the slot through the area, before the
copy. A transfer through shared memory on a registration the owner's detach
request ended (the xpmem attachment removed, or about to be) aborts in every
build.

Every build checks the attachment and target (`magic`), the capacity, a
put, get or signal through a registration its owner ended (above), the
region's generation on an in-process put or get and on a host peer's
through shared memory, the counter's generation on an in-process
contribution, on a host peer's through the area, and at the owner of a
remote signal or message, a signal that names a counter or region that does
not exist, re-arm legality, the weight of an owner-side contribution and
that its counter is not being destroyed, the conditions of `CmiCounterMove`
(no pending action, paired regions being destroyed, the counter not being
destroyed) and of `CmiCounterCreateFrom` (a state `CmiCounterMove` writes,
the same flags, an action exactly when the migrated counter had one), and that the
owner's calls (`CmiCounterContribute`, the landed counts,
`CmiCounterActionPending` and `CmiCounterMove` among them) run on the owner
PE.
The readiness aborts name the counter, its generation, the owner PE and the
round, and end with design 11's advice to use a message send.

## Quiescence detection

Reconverse has no QD of its own; Charm++ installs a function with
`CmiRegionSetQdHook`. It is called on the PE thread where the event happens:
created(1) when a put or signal into a counter with an action is issued (and
once more for a `local` counter with an action), processed(N) when a round's
action starts, and the unconsumed contributions at a destroy. A device put
or get also counts created(1) when issued and processed(1) at its batch's
completion, so that QD sees it from issue to completion whatever its
counters.
`CmiCounterContribute` of weight k into a counter with an action counts
created(k), processed with its round; into a counter with no action it is
not counted, as a contribution within a process is not. A counter's migration
counts nothing: its unconsumed contributions stay created on the old PE and
are processed on the new one, with the round that consumes them or at the
destroy. A contribution
to another process that no round processes, a put without a counter or one
into a counter with no action, counts created when issued and processed
where it lands (the polling PE, or the owner PE for a message); a get to
another process, created when issued and processed at its completion. Within
a process, and from a host peer through shared memory, a contribution into
a counter with no action is not counted, nor is a host put without a
counter or a host get, whose data is in place when the call returns (a
device put or get is counted from issue to completion, as above); a
contribution into a counter with an action counts as created when issued,
as within a process.
The hook is called from the scheduler and from completion callbacks at poll
time, on any PE of the process; it must be installed before the first
contribution, or created and processed never balance.
For a device region, quiescence flushes nothing: after it, and before
device work uses the data, the owner calls `CmiRegionLandedUncounted` for
puts without a counter, or `CmiCounterLanded` for a counter (see "The
GPUDirect flush"); a `CmiCounterValue` that returns 0 or less on a counter
with no action also flushes, and a counter with an action is flushed at its
firing.
