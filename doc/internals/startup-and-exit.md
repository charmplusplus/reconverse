# Start-up and exit

Only start-up—from `ConverseInit` to the point where every PE is running its
regular scheduler—is written so far. Exit (`ConverseExit`, `CmiNodeTeardown`)
and interop return mode (`CmiInteropReturnOnExit`, `ConverseInteropFinalize`)
remain to be added. The code is in `src/convcore.cpp`, with backend setup in
`src/comm_backend/comm_backend_internal.cpp` and scheduler entry in
`src/scheduler.cpp` and `src/scheduler_registered.cpp`. The survivor pass of a
rescalable run (`ConverseInitRescalable`, `ConverseInitSurvivor`) is covered in
[Shrink/expand: the rescale point](rescale.md).

There is no `charmrun` process and no separate communication thread: the job's
launcher starts one OS process per node, each process spawns its PE threads
directly, and every PE polls the network from its scheduler loop.

## Process-level start-up (`ConverseInit`)

Every process enters `ConverseInit(argc, argv, fn, usched, initret)` on its
main thread, before any PE thread exists:

1. **Early flags and guards.** Under `CMK_SHRINK_EXPAND`, a survivor pass
   (`_Cmi_rescalePass > 0`) branches straight to `ConverseInitSurvivor`.
   Otherwise `ConverseInit` parses `+glibc_tuned_malloc` and `++quiet`,
   installs crash handlers (`CmiInitCrashHandlers`, unless `+truecrash`), and
   reads the run-size option (`+pe`, `+ppn` or `+p`; default 1 PE per process).
2. **Communication backend.** `comm_backend::init(argv)` selects `+backend`
   (default `lci`, then `lcw`, then `none`), initializes the backend (including
   any MPI communicator supplied through `CmiInteropSetMpiComm`), and reads
   `Cmi_mynode` and `Cmi_numnodes`. On Linux, the main thread's CPU mask is
   saved across `comm_backend::init` and restored afterward, so a network driver
   that pins the opening thread does not confine the PE threads created later.
   When `gNumNodes == 1`, `comm_backend::init` closes and clears the backend at
   once so single-process runs use the fallback allocator with no backend
   overhead (backend-specific initialization belongs in
   [The communication backend](comm-backend.md)). `ConverseInit` then runs
   `comm_backend::barrier()`, records `Cmi_startTime`, and calls
   `RDMAInit(argv)`.
3. **Sizing and node-wide state.** `ConverseInit` validates the size flags,
   sets `Cmi_npes`, `Cmi_mynodesize` and `Cmi_nodestart`, and calls
   `comm_backend::checkThreads(Cmi_mynodesize)` (checking, for example,
   `MPI_THREAD_MULTIPLE` when MPI interop runs several PEs per process). It
   then registers `CommRemoteHandler` as the backend's active-message callback,
   calls `CmiRegionNodeInit(argv)` and `CmiInitHwlocTopology()` (which loads
   hwloc data only; binding PEs happens later if the layer above calls
   `CmiInitCPUAffinity`), parses queue and scheduler options
   (`CmiSchedulerInitArgs`), checks rescale refusals, sets up partitions
   (`CmiCreatePartitions`), and allocates the per-rank pointer arrays
   (`Cmi_queues`, `Cmi_urgentQueues`, `CmiHandlerTable`) and `CmiNodeQueue`.
4. **Pre-thread barrier.** A `comm_backend::barrier()` ensures every process
   has allocated its global tables before any PE thread starts.

## Spawning PE threads

`CmiStartThreads()` creates `Cmi_mynodesize - 1` joinable OS threads
(`pthread_create` on POSIX, `_beginthreadex` on Windows) for ranks `1` through
`Cmi_mynodesize - 1`, each running `converseRunPe(rank, 0)`. On macOS and
Windows it sets an 8 MiB stack size (overridable on any platform with
`CHARM_PE_STACKSIZE`). The main thread becomes rank `0` and calls
`converseRunPe(0, Cmi_initret)`.

## Per-PE start-up (`converseRunPe`)

Every PE thread runs the same sequence on its own copy of `argv`:

1. **Per-PE state (`CmiInitState`).** Sets thread-local `Cmi_state` (`pe`,
   `rank`, `node`) and `Cmi_myrank`, allocates this PE's `Cmi_queues[rank]`,
   `Cmi_urgentQueues[rank]`, `CmiHandlerTable[rank]` and `CsdSchedQueue`, and
   initializes RNG (`CrnInit`), direct RDMA, persistent channels and `Ccd`.
   Rank `0` creates the shared `CsdNodeQueue` and its lock. Ends with
   `CmiNodeBarrier()`.
2. **Backend device and poll table.** `comm_backend::initThread` assigns the
   rank to a backend device (and marks the first rank of each LCI device as its
   poller). If `CMK_TASKQUEUE` is enabled, the PE creates `CsdTaskQueue`.
   `CmiQueueRegisterInitThread()` builds this PE's 64-slot poll table for the
   default registered scheduler (a no-op under `+old-scheduler` and
   `+randomized_msgq`).
3. **Core handler registrations.** `CldModuleInit`, `CfutureModuleInit`,
   `CmiRegionPeInit`, `CmiExitHandler`, `collectiveInit` and `CcsInit` (where
   PE `0` opens the CCS server socket if `++server*` was given). Every PE
   registers these in the same order so handler indices match job-wide.
4. **Message pool and global barrier.** `comm_backend::init_mempool()` creates
   each PE's registered LCI message pool. A full barrier follows:
   `CmiNodeBarrier()`, then rank `0` calls `comm_backend::barrier()`, then
   `CmiNodeBarrier()`. Once past it, every PE's queues, handler table and
   message pool exist across the whole job, so messaging and collectives are
   safe.
5. **Hooks, user-level threads and `+ipc`.**
   - `CmiIsomallocInitFn` (if registered) runs here: after `collectiveInit`
     and the global barrier because it negotiates address space with a node
     reduction, and before `CthInit` so migratable thread stacks can use it.
   - `CthInit` and `CthSchedInit` wrap the OS thread as `CthMainThread` /
     `CthSchedulingThread` and register the thread-resume handlers.
   - `isHelperOn` is set to `1` (with a write fence) so helper work-stealing
     is active.
   - `CmiIpcCliInit` consumes `+ipc`/`+noipc`/`+ipcmode`; if `+ipc` is active
     in a multi-process run, `CmiInitCPUTopology` discovers host peers and
     `CmiIpcStartup` exchanges shared-memory segments (see
     [Shared-memory IPC](shared-memory-ipc.md#start-up)).
   - `CmiTraceFn` runs if registered.

## Start function and entering the scheduler

How a PE leaves `converseRunPe` depends on `usched`, `initret` (`everReturn`
for rank `0`; always `0` for ranks `> 0`) and `CharmLibInterOperate`:

| mode | rank `0` | ranks `> 0` |
|---|---|---|
| standard (`usched=0, initret=0`) | runs `Cmi_startfn`, then enters `CsdScheduler()` | runs `Cmi_startfn`, then enters `CsdScheduler()` |
| user-driven (`usched=1, initret=0`) | runs `Cmi_startfn` (which drives scheduling), then `ConverseExit()` | same |
| `ConverseInit`-returns (`initret=1`) | skips `Cmi_startfn` and returns from `ConverseInit` | runs `Cmi_startfn`, then `CsdScheduler()` if `usched=0` |
| interop (`CharmLibInterOperate != 0`) | runs `Cmi_startfn` (and `CsdScheduler()` if `usched=0`), then returns from `ConverseInit` | runs `Cmi_startfn`, then enters `interopWorkerLoop()` to follow rank `0`'s `StartInteropScheduler()` passes |

`CsdScheduler()` dispatches to `CsdSchedulerRegistered()` by default, or to
`CsdSchedulerOld()` (`+old-scheduler`) or `CsdSchedulerRandomized()`
(`+randomized_msgq`). Every PE stays in its scheduler loop until
`CmiStopFlag()` is set, then frees its `argv` copy and calls `ConverseExit()`.

## Barriers and invariants

- `CmiNodeBarrier()` polls `comm_backend::progress()` while waiting, because
  there is no comm thread to advance network operations during a barrier.
- The barrier at the end of `ConverseInit` guarantees `Cmi_queues`,
  `Cmi_urgentQueues`, `CmiHandlerTable` and `CmiNodeQueue` are allocated on
  every process before any PE thread starts.
- The `CmiNodeBarrier()` at the end of `CmiInitState` guarantees every local
  rank's queues and `CsdNodeQueue` exist before any PE posts to a peer.
- The global barrier after `comm_backend::init_mempool()` guarantees every PE
  of every process has registered its core handlers and initialized its
  message pool before `CmiIsomallocInitFn`, `+ipc` exchange, or `Cmi_startfn`
  sends any Converse message.
