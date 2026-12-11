# Duplicate frees of messages

Builds with error checking (the CMake option `RECONVERSE_ERROR_CHECKING`,
on by default where `CMK_OPTIMIZE` is 0) compile `CMI_MSG_FREE_CHECKS=1`,
which makes `CmiFree` detect a second free of a message, and the sends and
arrival paths detect a freed message. Production builds compile none of it.
The code is in `src/convcore.cpp`, around `CmiFree`; the mark and
`CMI_CHECK_NOT_FREED` are in `src/converse_internal.h`.

## The mark

A block's `CmiChunkHeader` holds its reference count. When `CmiFree` drops
the last reference, it stores `CMI_FREED_REFCOUNT` (0x3F0FF0F0) there before
the block can be reused. The value is positive, so `CmiAllocFindEnclosing`
does not take it for the offset of a nested message, and below
`CMK_PERSISTENT_REFBASE`, so it is not taken for a persistent receive
buffer.

The mark is only reliable while the block is not reused: once the allocator
hands it out again, `CmiAlloc` stores a count of 1.

## Where it is checked

`CmiFree` checks the count that its decrement returns, on the enclosing
block (where a nested message's count lives):

- `CMI_FREED_REFCOUNT`: a duplicate free.
- 0 or negative: also a duplicate free. `CmiAllocFindEnclosing` follows
  negative counts to the enclosing block, so a legal decrement never sees
  one there; 0 is a second free that raced the first, on another PE, before
  the first stored the mark.
- exactly `CMK_PERSISTENT_REFBASE`: a duplicate free of a persistent
  receive buffer, which holds that count between its release and the next
  delivery into it.

`CMI_CHECK_NOT_FREED` reads the header in front of a message and aborts on
the mark. It is used only where the buffer is known to come from
`CmiAlloc`, since the bytes in front of any other buffer may hold anything
or not be mapped:

- `CmiSyncSendAndFree` (in `CmiSyncSendAndFreeNoPersistent`),
  `CmiSyncNodeSendAndFree`, `CmiInterSyncSendAndFree`,
  `CmiInterSyncNodeSendAndFree` and `CmiSendPersistentMsg`, at entry: a freed
  message being sent.
- `CmiDeliverIpcBlockMsg` (an IPC pool block), before the message is queued
  for its handler: an IPC block carries the sender's header, so this catches
  a sender that freed a pool block after sending it. A network arrival is not
  checked: its buffer was just allocated by the receiving backend, and the
  sender's header does not travel.
- `CmiReference`, on the enclosing block.

These read the message's own header, so a freed nested message passes the
send checks and is caught by its next `CmiFree`.

Not checked:

- `CmiHandleMessage`, `CmiPushPE` and `CsdEnqueue`. The scheduler hands
  them buffers that are not from `CmiAlloc`: Cth resume tokens (`malloc`ed
  in `threads.cpp`), Charm++ CkLoop tasks (`new`/`malloc`), OpenMP task
  array elements. Reading in front of those could abort a correct program,
  and is an invalid read under AddressSanitizer.
- `CmiSyncSend`: its buffer need not come from `CmiAlloc`.

## Which PE reports

The abort says "(freed earlier on this PE)" when the block is in the
reporting thread's ring (below), and "(freed earlier)" otherwise. A message
with several references (`CmiReference`, or the shared copy that
`CmiForwardMsgToPeers` hands every peer of a nokeep message) is freed once
per reference, so the PE that hits the extra free may be a legal holder,
and the free that was one too many may have happened on another PE.
`+msg_free_history` records the stack of a free only on the thread that
made it, so the first free's stack is printed only when it was on the
reporting PE.

## The ring of held blocks

An ordinary block (from `comm_backend::malloc`) is not returned to the
allocator at once. Each thread keeps a FIFO ring of the blocks it freed
(`t_freed`, thread-local, so no lock): by default the last 64. A block
larger than 64 KiB (`kFreedMaxBlock`) is returned at once, which bounds
the held memory at 4 MiB per PE by default (N x 64 KiB with
`+msg_free_history N`). When the ring is full, the oldest block
goes back to the allocator. The ring belongs to the thread that drops the
last reference, which need not be the PE that allocated the block; the
backend's free already handles a block of another PE's pool.

Blocks of the shared-memory IPC pool (`CmiIsIpcBlock`) are marked but never
held, and persistent receive buffers are neither marked nor held (an idle
persistent buffer's count is `CMK_PERSISTENT_REFBASE`, which the check
uses): the IPC pool is a fixed arena
shared with other processes, and a persistent buffer belongs to its channel.
The IPC block is marked before `CmiFreeIpcBlock` returns it, since another
process may allocate it right after. An IPC block freed twice with a peer's
allocation of it in between is therefore not detected: the second free
finds a count of 1 and puts the block on the shared free list a second
time.

`CmiNodeTeardown` drains each PE's ring before `comm_backend::exitThread`,
and sets it off: blocks freed after that, by the progress calls of the exit
path, go to the allocator at once, before rank 0 destroys the pools.

## Stacks

With `+msg_free_history N` (1 to 65536), the ring holds N blocks (each at
most 64 KiB) and records the stack of each free (24 frames,
`CmiCaptureStack` in `src/backtrace.cpp`). On a duplicate free of a block
still in the ring of the same thread, the abort first prints that stack,
then `CmiAbort` prints the current one. Without the option, the abort says
whether the block was freed earlier on this PE (found in its ring) and
suggests the option.

Tests: `tests/msg_double_free`. `double_realloc` and `double_window` fail
if the ring is turned off.
