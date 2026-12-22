# Zero-copy and RDMA

This chapter is partial: it covers the registrations of device buffers. The
code is in `src/conv-rdma.cpp`.

## Registrations of device buffers

A zero-copy transfer between processes needs its buffers registered with the
network. `CmiSetRdmaBufferInfo` registers a buffer and `CmiDeregisterMem`
releases it; Charm++ calls the pair once per message for a `nocopydevice`
buffer, at both ends.

Registering device memory is slow, and slower the more PEs of a host do it.
With CUDA on InfiniBand, LCI exports the buffer as a DMA-BUF
(`cuMemGetHandleForAddressRange`) and registers that; the export and the
deregistration take a driver lock that all processes and devices of the host
share. LCI's registration cache, which makes repeated transfers of a host
buffer cheap, leaves CUDA memory out, because it is not told when device
memory is freed (uiuc-hpc/lci#238).

So `CmiSetRdmaBufferInfo` keeps the registrations of device buffers itself.
What makes that safe is the allocation id (`CmiDeviceOps::allocationId`, the
driver's buffer id): it is unique per allocation for the life of the process,
so an entry whose id is no longer the pointer's belongs to memory that was
freed.

- **An entry** (`DeviceReg`) registers a whole allocation, as the device
  operations' `allocationBase` gives it, and is found by any buffer inside
  it: a buffer sent with a different length, or a slice of a larger
  allocation, uses the same entry. It holds the allocation id, the backend's
  registration, and the number of `CmiSetRdmaBufferInfo` calls that have not
  been matched by a `CmiDeregisterMem`, its users. A table without
  `allocationBase` registers per call.
- **An allocation larger than** `+nocopy_device_reg_whole_max_mb` (2048 MiB
  by default) gets an entry per buffer instead, covering just
  `[ptr, ptr + size)` with the allocation's id; a later buffer that it covers
  hits it. The entries live in the same list and follow the same rules. Two
  buffers of one such allocation that overlap replace each other's entry
  (the second's miss takes the first off the list, and an entry in use stays
  registered until its last user), so alternating between them makes a
  registration each time but stays correct.
- **The remote key** a buffer's handle carries counts from the buffer, not
  from the allocation: `CmiSetRdmaBufferInfo` passes the pointer to
  `comm_backend::getRMR`, which sets LCI's `rmr.base` to it and keeps
  `mr_base`, the registration's start. A peer's put (`issueRput`,
  `issueRputSignal`, `CmiRdmaPutRaw`) gives a displacement from `rmr.base`;
  ibv writes to `rmr.base + disp`, and ofi to the same, or to
  `rmr.base - mr_base + disp` where the provider addresses by offset. A get
  gives the remote address itself.
- **A use** asks for the pointer's allocation id and compares it with the
  entry's. If they differ, the entry is taken off the list and the buffer's
  allocation is registered as a new one. A miss asks for the allocation's
  range, and takes every entry over it off the list: those can only be of
  freed allocations. A hit does not ask.
- **A new entry** is used by the call that made it until that call's
  `getRMR` has returned, which registers it on that call's LCI device; a use
  by another thread before then registers its own buffer for that one
  transfer, so the allocation is registered once on that device. With
  `+lci_ndevices` above 1, a transfer posted on another device registers
  the entry there the first time (`getDeviceMR`); threads that do so for one
  device at the same time each register it, and all but the first to store
  theirs (a compare-exchange on the device's slot) deregister them.
- **A miss** also asks for the allocation ids of up to 128 other entries
  (`kDeviceRegChecks`), taking them in turn, and takes those of freed
  allocations off the list. A registration can keep the memory it covers in
  use (see the limits below), so a freed allocation's memory returns to the
  device only when its entry goes: at the next miss with up to 128 entries,
  and within 8 misses with 1024. The number is a compromise, measured on a
  GB200 with InfiniBand and one allocation replaced per step:
  - With 4 checks, a program with 170 allocations of 1 GiB, on a device with
    183 GiB, ran out of memory at step 17, with 13 GiB of freed memory in
    use. With 128 it held at most 1 GiB.
  - A miss takes about 12 us longer than with 4 checks (99 us against 88 us
    with 1000 entries). Checking all 1000 under the lock, as this cache first
    did, took 166 us.

  The queries run outside the cache's lock; a hit takes the lock once and
  makes one id query. The case of memory freed and then allocated before any
  further miss remains: a `cudaMalloc` right after a `cudaFree` can still find
  the freed memory held, and fail near capacity.
- **An entry off the list** is deregistered at once if it has no users, and
  otherwise by the last of them. A program may free a source once it knows
  that the data arrived, before the release reaches this process.
- **The number of entries** is limited (`+nocopy_device_reg_cache`, 1024 by
  default). When the list is full, the least recently used entry without users
  makes room: entries without users are kept in a list of their own, in order
  of last use, so finding it takes constant time. A working set of more
  allocations than the limit, used in turn, gets no hits at all: each use
  evicts the entry the next one needs. When all have users,
  `CmiSetRdmaBufferInfo` makes a registration that its `CmiDeregisterMem`
  releases, as it does for host memory.
- **A release** (`CmiDeregisterMem`) takes the cache's lock only while some
  entry exists, so host buffers, and every buffer when the cache is off or
  has never been used, skip it. In a CUDA or HIP build each registration of a
  host buffer still asks the driver whether the pointer is device memory
  (`pointerDevice`, about 200 ns with CUDA).
- `CmiDeviceRegistrationsMade` and `CmiDeviceRegistrationsHeld` count the
  entries made and those not yet deregistered, for tests.

Limits:

- The id check is what keeps a registration of freed memory from being used.
  It covers CUDA (`CU_POINTER_ATTRIBUTE_BUFFER_ID`); the id was measured to
  change per allocation for `cudaMalloc` memory and for memory from the
  default `cudaMallocAsync` pool (A40, CUDA 13.2: an address reused by the
  pool gets a new id). Other pools have not been checked.
  `HIP_POINTER_ATTRIBUTE_BUFFER_ID` is used the same way but has not been
  checked.
- Below this cache, LCI keeps a registration cache of its own. uiuc-hpc/lci#239
  bypasses it for CUDA device memory only, so with HIP on InfiniBand (ibv) a
  new registration of a reallocated buffer still relies on LCI's cache having
  seen the `hipFree`. libfabric's own cache, on OFI, has not been checked.
- A registration keeps freed memory in use on InfiniBand with DMA-BUF:
  measured on a GB200 (CUDA 13.5 driver), 2 GiB stayed in use after its
  `cudaFree`, until `ibv_dereg_mr`. Registering a part of an allocation holds
  all of it. Other networks and HIP have not been measured.
- An entry registers the whole allocation, so a small buffer in a large one
  registers all of it, up to `+nocopy_device_reg_whole_max_mb`; beyond it, an
  entry per buffer. For the default `cudaMallocAsync` pool,
  `allocationBase` (`cuMemGetAddressRange`) returns each buffer's own range,
  not the pool's (measured on the A40, as above); `allocationBase` and
  `allocationId` must name the same allocation.

The lookup uses the installed device operations, or the native ones if none
are installed. A buffer that is not device memory, or has no allocation id,
is registered per call.

Regions keep the registrations of device sources and get destinations in a
list of their own ([Regions, counters and targets](persistent-family.md),
`+region_device_reg_cache`), also by allocation. There a
transfer in flight on freed memory is an error; here it cannot be told from a
release that is still on its way.
