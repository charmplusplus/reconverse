# The communication backend

Only the layout of message memory is written so far. The code is in
`src/comm_backend/lci/comm_backend_lci.cpp` (`CommBackendLCI::malloc` and
`free`), `src/mempool.C` and `src/mempool.h`, and the fallback allocator in
`src/comm_backend/comm_backend_internal.cpp`.

## Message memory layout

The data of every block that `CmiAlloc` returns is aligned to
`CMI_ALLOC_ALIGN` (64 bytes, `include/converse.h`), because it can be the
destination of a network write: LCI receives a message straight into a
`CmiAlloc` block, and Charm++ places zero-copy receive buffers inside one. A
NIC writes into a destination that is not 64-byte aligned more slowly (two to
three times on Slingshot, for any transfer size); the alignment of the source
does not matter. `comm_backend::malloc` returns the data, with the block's
`CmiChunkHeader` immediately before it, and `comm_backend::free` takes the
data back.

| allocator | allocation | data starts at |
|---|---|---|
| LCI message pool (`ALIGN64(n)` < `BIG_MSG`, 16 MiB) | a pool slot | slot + `ALIGNBUF` (128) |
| LCI, outside the pool | `posix_memalign(ALIGNBUF)`, registered on its own | allocation + `ALIGNBUF` |
| no backend allocator (one process, LCW) | `std::malloc` of `n` + 96 bytes | the first aligned address at least 40 bytes in |
| persistent receive buffer (`persist-comm.cpp`) | `alignedAlloc(CMI_ALLOC_ALIGN)` | allocation + `kMsgOffset` (64) |

A pool slot is aligned because `alloc_mempool_block` aligns pool blocks to
`ALIGNBUF`, the first slot starts `MEMPOOL_BLOCK_SLOTS_OFFSET` bytes into a
block (`MEMPOOL_POOL_SLOTS_OFFSET` in a pool's first block), both multiples
of `CMI_ALLOC_ALIGN`, and every slot size is a power of two of at least 64
bytes, so the slots that splitting and merging make stay aligned. A slot
begins with its `mempool_header` (48 bytes); `mempool_malloc` returns the
address after it, which is what `mempool_free`, `mempool_owner` and
`mempool_free_remote` take back (the last links freed blocks through its
first word, in the unused bytes before the `CmiChunkHeader`). A request for
`n` bytes asks the pool for `ALIGNBUF - sizeof(mempool_header) + ALIGN64(n)`
bytes. `CommBackendLCI::free` computes the allocation as the data minus
`ALIGNBUF`, and tells the two kinds apart by the block's size field.

The fallback allocator keeps `std::malloc` (an aligned allocation is slower
in glibc, and this path carries every message of a one-process run). The
data must be at least 40 bytes in (the `CmiChunkHeader` and, before it, the
address `std::malloc` returned, which `free` reads back). `std::malloc`
returns memory aligned to `alignof(std::max_align_t)` (16), so the data is at
most 40 rounded up to 16, plus 64 - 16, that is 96 bytes in, and the request
is `n` + 96 bytes. A block it made has the registration `MR_NULL`
in its header, which is how `comm_backend::free` recognizes it.

Not aligned: a shared-memory IPC block's data is at block +
`sizeof(CmiIpcBlock)` + `sizeof(CmiChunkHeader)` (80 bytes), and blocks are
16-byte aligned in the segment ([Shared-memory IPC](shared-memory-ipc.md));
the processor copies into them, not a NIC.
