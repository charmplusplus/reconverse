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

- **An entry** (`DeviceReg`) is found by the buffer's address and size. It
  holds the allocation id, the backend's registration, and the number of
  `CmiSetRdmaBufferInfo` calls that have not been matched by a
  `CmiDeregisterMem`, its users.
- **A use** asks for the pointer's allocation id and compares it with the
  entry's. If they differ, the entry is taken off the list and the buffer is
  registered as a new one.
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
  of last use, so finding it takes constant time. When all have users,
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
  change per allocation for `cudaMalloc` memory only, not for memory from
  `cudaMallocAsync` pools. `HIP_POINTER_ATTRIBUTE_BUFFER_ID` is used the same
  way but has not been checked.
- Below this cache, LCI keeps a registration cache of its own. uiuc-hpc/lci#239
  bypasses it for CUDA device memory only, so with HIP on InfiniBand (ibv) a
  new registration of a reallocated buffer still relies on LCI's cache having
  seen the `hipFree`. libfabric's own cache, on OFI, has not been checked.
- A registration keeps freed memory in use on InfiniBand with DMA-BUF:
  measured on a GB200 (CUDA 13.5 driver), 2 GiB stayed in use after its
  `cudaFree`, until `ibv_dereg_mr`. Registering a part of an allocation holds
  all of it. Other networks and HIP have not been measured.

The lookup uses the installed device operations, or the native ones if none
are installed. A buffer that is not device memory, or has no allocation id,
is registered per call.

Regions keep the registrations of device sources and get destinations in a
list of their own ([Regions, counters and targets](persistent-family.md),
`+region_device_reg_cache`), by allocation rather than by buffer. There a
transfer in flight on freed memory is an error; here it cannot be told from a
release that is still on its way.
