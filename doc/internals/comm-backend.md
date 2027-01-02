# The communication backend

Only startup, abort, locked memory, the layout of message memory and the
completion of a put are written so far.

## Startup

The code is `comm_backend::init` in
`src/comm_backend/comm_backend_internal.cpp`, and `parseArgs`,
`bootstrapNumProcesses` and `closeBootstrap` in
`src/comm_backend/lci/comm_backend_lci.cpp`.

**The LCI backend's flags.** In a build with LCI, `comm_backend::init` first
calls `lci_impl::parseArgs`, which removes the backend's flags (`+lci_ndevices`,
`+[no]mempool_remote_free`, `+lci_max_rdv_sends`, ...) from argv and keeps
their values; `CommBackendLCI::init` reads them from there. That happens
whichever backend runs and however many processes the job has. A job of one
process does not call `CommBackendLCI::init`, and a flag left in argv reaches
the program: Charm++'s `init.C` warns that a `+` argument was not parsed, and a
program that reads its own arguments takes the flag and its value as its own.
Launch lines carry these flags across process counts, so a run of one process
must consume them too, as `CmiInitCPUAffinity` consumes its flags in a build
that cannot bind threads.

**The process count before LCI.** `bootstrapNumProcesses` opens LCI's
process-management bootstrap (`LCT_init`, `LCT_pmi_initialize`) and returns
`LCT_pmi_get_size`. That is the bootstrap `lci::global_initialize` uses: a PMI
client, LCI's TCP bootstrap, the file bootstrap of `lcrun`, or one process when
no launcher serves one. LCT counts its initializations (`lct::init_count`,
`lcti_pmi_init_count`), so `lci::global_initialize`'s own `LCT_init` and
`LCT_pmi_initialize` take over the open bootstrap, and `lci::global_finalize`
leaves it open; `CommBackendLCI::exit` calls `closeBootstrap` after it.

For a job of one process, `comm_backend::init` closes the bootstrap and does
not start LCI: such a job never uses the network, and LCI's initialization
aborts the run when it finds no network backend ("No available network
backend found"), as on a workstation with no RDMA device and no libfabric
provider. A job of several processes starts LCI, and still stops there when it
has no network.

**Separate copies.** A launcher may start several processes that each run as
a job of one. `warnIfLauncherStartedMore` then prints a warning from the
launcher's first process (`SLURM_STEP_NUM_TASKS`, `OMPI_COMM_WORLD_SIZE` or
`PMI_SIZE` above 1; rank 0 by `SLURM_PROCID`, `OMPI_COMM_WORLD_RANK` or
`PMI_RANK`). The cases:

- `+backend none`, or a build without a network backend.
- A launcher whose PMI service LCT does not reach. Slurm's `cray_shasta` plugin
  sets `PMI_RANK` and `PMI_SIZE` but neither `PMI_FD` nor `PMI_PORT`; Cray's
  PMI library talks to it, but LCT's own PMI-2 client finds no service and
  starts as a singleton. Open MPI's `mpirun` serves only PMIx, and sets no
  `PMI_RANK`, so an LCT without its PMIx client falls through to one process.
  `srun --mpi=pmi2` serves LCT's own PMI-2 client, hence the hint in the
  warning.

`srun` without a PMI plugin (`--mpi=none`) usually does not get here: LCT's
file bootstrap counts the step's tasks (`SLURM_STEP_NUM_TASKS`) and joins them
through files in `~/.tmp`. It is a warning, not an error, because running one
copy per task of a job step on purpose is a valid use.

## Abort

`CmiAbort` (`src/convcore.cpp`) runs the flush functions and the program's
abort hook, calls `comm_backend::abortAll`, which asks the backend to end
every process of the job (`LCT_pmi_abort`, `MPI_Abort`), and then calls
`abort()`. `CmiAbortWithJob`, which ends a process when another launch of
its job has ended, does the same without the hook. Any of these steps may
end this process with `exit()` instead: `PMI2_Abort` in LCI's own PMI-2
client does, and so may an `MPI_Abort` in a hook. `exit()` runs the exit
functions and static destructors while the process's other PE threads still
run. The IPC pool and the region arena free and unmap nothing at exit
(shared-memory-ipc.md, "Exit"), but other static destructors tear down
state that those threads still read. So both functions, right after
printing the reason, register once per process an `atexit` handler that
calls `abort()`: a handler registered after a static object was constructed
runs before its destructor, so such an `exit()` ends the process as
`CmiAbort` does, with SIGABRT. A hook that ends the process itself should call `_Exit(code)` or
`MPI_Abort`: an `exit()` from the hook, or from anything else during the
abort, ends in `abort()`.

## Locked memory

The code is `prepareLockedMemory` in
`src/comm_backend/lci/comm_backend_lci.cpp`, which `comm_backend::init` calls
for a job of several processes, after `bootstrapNumProcesses` and before LCI
starts.

InfiniBand and RoCE register memory, and registering locks it, against
`RLIMIT_MEMLOCK`. LCI registers its packet pool on each device at startup
(`LCI_ATTR_NPACKETS` × `LCI_ATTR_PACKET_SIZE`, 512 MB with the defaults), so
under a low limit LCI's start aborts (`fi_enable` on verbs;ofi_rxm, "Cannot
allocate memory"). Two common ways to get there: Slurm passes on the soft limit
of the submitting shell, often 8 MB, while slurmd's hard limit is unlimited;
and a process started over ssh gets the login limits, often 8 MB soft and hard,
which only the administrator can raise (`memlock` in `/etc/security/limits.d`,
and possibly sshd's `LimitMEMLOCK`).

`prepareLockedMemory` first raises the soft limit to the hard limit, which is
enough under Slurm. It computes what LCI will register as
`CommBackendLCI::init` sizes the pool (the same environment variables and
defaults, `adjustPacketCounts`, and `+lci_ndevices` from `parseArgs`). A process
whose hard limit is below that, on a host with an RDMA device
(`/sys/class/infiniband` not empty), is low.

All processes must use the same network backend and libfabric provider, so
every process publishes its verdict in the bootstrap's key-value store
(`LCT_pmi_publish` of `reconverse_memlock_<rank>`, `LCT_pmi_barrier`, then
`LCT_pmi_getname` for every rank), and all of them decide alike. The exchange
is collective: every process takes part, whatever its environment, because LCI's
bootstrap uses the same store and barriers afterwards, and a process that
skipped the exchange would meet the others' barrier there.

If any process is low:
- An LCI without the ofi backend (`LCI_BACKEND_ENABLE_OFI` in
  `lci_config.hpp`), or a run with `LCI_ATTR_BACKEND` naming another backend,
  has no TCP to fall back to: the first process prints the advice as an error,
  and every process exits (`CmiStartupExit`), instead of LCI's "Cannot
  allocate memory". This does not depend on `FI_PROVIDER`, which LCI's ibv
  backend ignores, so all processes decide alike.
- Otherwise every process sets `LCI_ATTR_BACKEND=ofi` (unless it is set), so
  that all use LCI's ofi backend: LCI takes the first available backend of
  `LCI_NETWORK_BACKENDS` (`ibv;ofi` by default), and its ibv backend is
  available on any host with an RDMA device. A process without `FI_PROVIDER`
  sets `FI_PROVIDER=tcp`; a set `FI_PROVIDER` is the user's choice and is kept.
  The first process prints a warning naming the first low host.
- Libfabric reads `FI_PROVIDER` once, the first time it is used in the
  process. With MPI interoperation, an MPI library that uses libfabric may have
  read it before reconverse starts, and setting it then has no effect.

The value each process publishes is `-` or `<limit in KB>:<host>`, without
spaces, which LCT's PMI-1 client could not carry.

## Message memory layout

The code is in `src/comm_backend/lci/comm_backend_lci.cpp`
(`CommBackendLCI::malloc` and `free`), `src/mempool.C` and `src/mempool.h`,
and the fallback allocator in `src/comm_backend/comm_backend_internal.cpp`.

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

## Completion of a put

The code is `CommBackendLCI::postOp` (a `PendingOp::PUT`) and
`CommBackendLCI::issueRputSignal` in `src/comm_backend/lci/comm_backend_lci.cpp`.

`comm_backend::issueRput` runs its `localComp` once the data is in the target
buffer. Its callers depend on that: `CommRputLocalHandler` (`src/conv-rdma.cpp`)
raises the destination's acknowledgement from it, and `persistentPutDone`
(`src/persist-comm.cpp`) sends the receiver its notification. Each is an
ordinary message, and the network may deliver a message before a write that
was posted earlier to the same process: libfabric's efa provider does not
order a send after a write, nor, by its advertised order, does cxi (no
`FI_ORDER_SAW` in `CXIP_MSG_ORDER`, `prov/cxi/include/cxip.h`; not observed),
and with `+lci_ndevices` above 1 the write and the message can leave on
different devices.

LCI reports a completion with one of two meanings (`comp_semantic`):
`memory`, the default, once the source may be reused, and `network`, once the
network operation has completed. LCI posts a write with `FI_DELIVERY_COMPLETE`
(ofi), whose completion comes after the data is placed at the target, or
signalled (ibv), whose completion follows the target's acknowledgement.
Under `memory`, LCI injects a put of at most `max_inject_size` bytes (64 by
default, `LCI_ATTR_MAX_INJECT_SIZE`, lowered to the provider's limit): the
provider copies the source during the call, LCI returns `done`, and nothing
waits for the write to be delivered. A message
sent from `localComp` can then reach the target before the data. On EFA,
`rdma_ping` read stale bytes after the acknowledgement for puts of 1, 7 and 63
bytes, and never with `LCI_ATTR_MAX_INJECT_SIZE=0`.

So `postOp` posts every put with `comp_semantic(network)`. LCI then neither
injects it nor completes it in the call: a put that fits the inject size, or
one without a registration that LCI copies into a packet, completes after
delivery. A block of the shared-memory IPC pool has no registration
(`MRFIELD` is `MR_NULL`), so a pool message that a handler forwards over a
persistent channel is such a put. A put with a registration of more than
`max_inject_size` bytes is a zero-copy write, whose completion is the
network's under either meaning. Messages (`issueAm`) keep the inject path,
since their data travels in them. `CmiRdmaPutRaw` also goes through
`issueRput`; it reports no completion.

`postOp` aborts if LCI reports a put done in the post call. LCI cannot under
`network` (it asserts so itself), so the abort fires only if the semantic is
lost. Without `comp_semantic(network)`, the existing tests that make small
puts between processes abort there: `rdma_ping` (puts of 1, 7 and 63 bytes),
`persistent` and `persistent_large` (iteration 0 sends a 48-byte message
through a channel), and `put_signal-2proc` with its `-2dev`, `-emulated` and
`-nosignal` variants (64-byte `CmiRdmaPutRaw` markers; LCI injects up to and
including `max_inject_size`).

A put with signal is one operation where the provider has a write with
immediate data: the target's completion is raised after the data is placed,
so it may be injected (`memory`). Its `localComp` then means only that the
source may be reused; the target learns of the data from the signal.
`CmiIssueRputSignal` passes `CommRputLocalHandler`, so its Direct API
acknowledgement does not follow the data. Where LCI emulates the put with
signal with a write and then a message, and with `+lci_put_signal_emulate`,
the write is posted with `network` for the same reason as a plain put (the
comment at `issueRputSignal`).
