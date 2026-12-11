# Duplicate frees of messages

Builds with error checking (the CMake option `RECONVERSE_ERROR_CHECKING`,
on by default where `CMK_OPTIMIZE` is 0) compile `CMI_MSG_FREE_CHECKS=1`,
which makes `CmiFree` detect a second free of a message, and a freed
message being handled, sent or referenced. Production builds compile none
of it. The code is in `src/convcore.cpp`, around `CmiFree`.

## The mark

A block's `CmiChunkHeader` holds its reference count. When `CmiFree` drops
the last reference, it stores `CMI_FREED_REFCOUNT` (0x3F0FF0F0) there before
the block can be reused. The value is positive, so `CmiAllocFindEnclosing`
does not take it for the offset of a nested message, and below
`CMK_PERSISTENT_REFBASE`, so it is not taken for a persistent receive
buffer. The checks:

- `CmiFree`: the decrement returns the previous count, and a previous count
  of `CMI_FREED_REFCOUNT` is a duplicate free. A nested message is checked
  through its enclosing block, which is where the count lives.
  A previous count of exactly `CMK_PERSISTENT_REFBASE` is a duplicate free
  of a persistent receive buffer: the buffer holds that count between its
  release and the next delivery into it.
- `CmiHandleMessage`, `CmiSyncSendAndFree` (through
  `CmiSyncSendAndFreeNoPersistent`) and `CmiReference`: the header carries
  the mark. `CmiReference` checks the enclosing block; the other two read
  the header in front of the message itself, so a freed nested message
  passes them and is caught by its next `CmiFree`. `CmiSyncSend` is not
  checked: its buffer need not come from `CmiAlloc`, and the bytes in
  front of it may not be mapped.

The mark is only reliable while the block is not reused: once the allocator
hands it out again, `CmiAlloc` stores a count of 1.

## The ring of held blocks

An ordinary block (from `comm_backend::malloc`) is not returned to the
allocator at once. Each thread keeps a FIFO ring of the blocks it freed
(`t_freed`, thread-local, so no lock): by default the last 64, and at most
4 MiB of message bytes; a larger message is returned at once. When the ring
is full, the oldest block goes back to the allocator. The ring belongs to
the thread that drops the last reference, which need not be the PE that
allocated the block; the backend's free already handles a block of another
PE's pool.

Blocks of the shared-memory IPC pool (`CmiIsIpcBlock`) and persistent
receive buffers are marked but never held: the IPC pool is a fixed arena
shared with other processes, and a persistent buffer belongs to its channel.
The IPC block is marked before `CmiFreeIpcBlock` returns it, since another
process may allocate it right after.

`CmiNodeTeardown` drains each PE's ring before `comm_backend::exitThread`,
and sets it off: blocks freed after that, by the progress calls of the exit
path, go to the allocator at once, before rank 0 destroys the pools.

## Stacks

With `+msg_free_history N` (1 to 65536), the ring holds N blocks and at most
N x 64 KiB, and records the stack of each free (24 frames,
`CmiCaptureStack` in `src/backtrace.cpp`). On a duplicate free of a block
still in the ring of the same thread, the abort first prints that stack,
then `CmiAbort` prints the current one. Without the option, the abort says
whether the block was freed earlier on this PE (found in its ring) and
suggests the option.

Tests: `tests/msg_double_free`.
