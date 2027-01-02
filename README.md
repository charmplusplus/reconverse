# reconverse
Complete an mostly backward compatible implementation of a new scheduling and communication layer, primarily used for Charm++. 
This is a clean reimplementation of Converse without the complexities and deadcode that had accumulated in the old Converse. It is a complete task-based runtime system, that can be used in a stand-alone mode (i.e without Charm++), and with support for message-driven scheduling, multiple queues, user-level threads and communication. It schedules execution on CPUs as well as GPGPUs.   

## Documentation

- [Reconverse on Windows](README.windows.md): building and testing a single-process Reconverse with MSVC.
- [Reconverse internals](doc/internals/README.md): how the runtime works inside, one chapter per subsystem. Chapters so far:
  - [Shared-memory IPC](doc/internals/shared-memory-ipc.md): how the `+ipc` pool works: segments and blocks, its lists and why they need no lock, the send, receive and free paths, message order, memory use and start-up.
- [Converse and Reconverse](doc/converse-and-reconverse.md): how reconverse differs from classic Converse, with a block diagram of the modules and their interfaces, a side-by-side comparison, API compatibility notes, and what returns for AMPI (isomalloc, migratable threads).

## Build Reconverse

### Build Reconverse with Single-node Support

If you want to run Reconverse locally (single node), all you have to do is the following:  

```
$ cd reconverse
$ mkdir build
$ cd build
$ cmake ..
$ make
```

##### CMake Configure options
You can configure the build by passing options to CMake with:

```bash
cmake -D<option_name>=<value> ..
```

Some general options include:

* **`RECONVERSE_ENABLE_CPU_AFFINITY`** (`ON` by default if HWLOC is found)
  Enables CPU affinity support via [hwloc](https://www.open-mpi.org/projects/hwloc/). Requires HWLOC to be installed.
  If CMake does not find it on its own, set the environment variable `HWLOC`, or pass `-DHWLOC_ROOT_DIR=<prefix>`, to the hwloc install prefix (the directory that holds `include/` and `lib/`); only that directory is then searched. `-DHWLOC_ROOT=<prefix>` adds the prefix to the normal search instead. On Windows, `libhwloc-15.dll` from the prefix's `bin\` must also be on `PATH` at run time.

* **`RECONVERSE_ENABLE_XPMEM`** (`OFF` by default)
  Builds the XPMEM backend for shared-memory IPC in addition to the POSIX
  shared memory one, so that `+ipcmode xpmem` can use it (`auto` never picks
  it; see [Mechanisms](#mechanisms)). Requires an XPMEM installation;
  point CMake at it with `-DXPMEM_ROOT=<prefix>` if it is not in `/opt/xpmem`.
  The `-xpmem` ctest entries it adds need `/dev/xpmem` where the tests run.

* **`RECONVERSE_USE_JEMALLOC`** (`OFF` by default)
  Links jemalloc's `libjemalloc_pic.a` into libreconverse (whole-archive), so
  jemalloc's `malloc`/`free` replace libc's for the whole process; no change is
  needed in Charm++ or the application. Messages are allocated on one PE and
  freed on another, which glibc's malloc handles slowly with many threads
  (reconverse#271). Point CMake at the install with `-DJEMALLOC_ROOT=<prefix>`.
  Build jemalloc 5.4.0 from the release tarball with
  `./configure --prefix=<prefix> && make -j && make install`; the default build
  produces `libjemalloc_pic.a`. jemalloc keeps its metadata out of line, so the
  header reconverse puts in front of each message is unaffected. Startup prints
  `Reconverse> allocator: jemalloc` when this is on.

* **`RECONVERSE_SEED_LB`** (`neighborhood` by default)
  The seed balancer: where messages that may run on any PE, such as Charm++
  chares created on `CK_PE_ANY`, run. `rand` sends each to a random PE.
  `neighborhood` keeps it on the PE that created it until a neighbor in a
  random graph has less work, and prefers neighbors in the same process. Its
  run-time options (`+cldC`, `+cldSeedStats`
  and others) and its limits are in
  [Seed balancing](doc/internals/seed-balancing.md).

* **`RECONVERSE_SHRINK_EXPAND`** (`OFF` by default; Charm++ passes it as `CMK_SHRINK_EXPAND`)
  Lets a program rescale its job without a restart (see
  [No-restart rescale](#no-restart-rescale-reconverse_shrink_expand)). Defines
  `CMK_SHRINK_EXPAND` in `converse_config.h`. A program started through
  `ConverseInitRescalable` must run one PE per process. Programs started
  through `ConverseInit` behave as before.

* **`CMAKE_BUILD_TYPE`** (not set by default)
  Selects the build type and corresponding compiler flags. For example:

  * `Release`: compiles with `-O3`
  * `Debug`: compiles with `-g`

### Build Reconverse with Multi-node Support

Currently, Reconverse has two communication backends:
- LCI (https://github.com/uiuc-hpc/lci): the preferred backend for Infiniband, RoCE, and Slingshot-11 clusters. It is expected to achieve better performance than MPI.
- LCW (https://github.com/JiakunYan/lcw): the fallback backend for traditional MPI clusters. It is compatible with a wide range of hardware but may not achieve the same performance as LCI. LCW is merely a active message wrapper layer for MPI.

##### LCI Backend Options

* **`RECONVERSE_TRY_ENABLE_COMM_LCI2`** (`ON` by default)
  Enables the LCI backend, with the LCI chosen as described under "Which LCI is used" below. `OFF` builds without it.

* **`RECONVERSE_AUTOFETCH_LCI2`** (`ON` by default)
  Fetches and builds the pinned LCI commit when no installed LCI is named. `OFF` turns the fetch off: an installed LCI is then looked for wherever CMake looks by default, and without one the LCI backend is left out.

* **`RECONVERSE_AUTOFETCH_LCI2_TAG`** (defaults to the pinned commit hash)
  The LCI commit, tag, or branch to fetch. The pin is the commit this reconverse is tested with. In a build with `RECONVERSE_SHRINK_EXPAND=ON` the next variable chooses the LCI, unless this one is set to another commit than the pin.

* **`RECONVERSE_RESCALE_LCI2_TAG`** (defaults to a commit of charmplusplus/lci)
  Only with `RECONVERSE_SHRINK_EXPAND=ON`: the commit fetched from https://github.com/charmplusplus/lci instead of the pin, because removing and adding processes needs LCI functions (`reconfigure_peers`) that uiuc-hpc/lci does not have, and because its attribute `ofi_provider_name` names the provider in use, by which a process that joins is compared with the job. It is not used when `RECONVERSE_AUTOFETCH_LCI2_TAG` is set to another commit than the pin. Set it to the empty string to fetch the pin itself. With an LCI without these functions a rescale can keep every process, and a request to change them is refused.

* **`FETCHCONTENT_SOURCE_DIR_LCI`** (not set by default)
  Path to a local LCI source tree, built in place of the fetched one (for working on LCI itself).

* **`LCI_ROOT`** (CMake variable or environment variable) or **`LCI_DIR`**
  Use the installed LCI at that prefix (`LCI_ROOT`), or whose `LCIConfig.cmake` is in that directory (`LCI_DIR`).

* **`RECONVERSE_LCI_PORTABLE`** (`OFF` by default)
  Builds a fetched LCI whose libraries run on machines other than the build host; see "Portable LCI build" below.

##### Which LCI is used

Reconverse is tested with one LCI commit, `RECONVERSE_AUTOFETCH_LCI2_TAG` in
`CMakeLists.txt` (with `RECONVERSE_SHRINK_EXPAND=ON`, `RECONVERSE_RESCALE_LCI2_TAG`), and builds that commit unless told otherwise. In order:

1. `FETCHCONTENT_SOURCE_DIR_LCI` set: that source tree.
2. An installed LCI named by `LCI_ROOT` (`-DLCI_ROOT=` or the environment), `-DLCI_DIR=`, or `LCI_DIR` in the environment. Only those locations are searched; if no usable LCI 2 is there, configuring stops with an error.
3. An installed LCI under the CMake variable `CMAKE_PREFIX_PATH` (`-DCMAKE_PREFIX_PATH=` on the cmake line). Only those prefixes are searched; without an LCI there, the next rule applies. The environment variable `CMAKE_PREFIX_PATH` does not count: module systems set it for whatever packages are loaded, so it does not show that you chose this LCI. Set `LCI_ROOT` instead.
4. Otherwise the pinned commit is fetched from GitHub and built, unless `RECONVERSE_AUTOFETCH_LCI2=OFF`, in which case CMake's default search is used (system prefixes such as `/usr/local`, `/opt/lci*`, and the prefixes of directories on `PATH`). LCI needs libibverbs or libfabric: when neither is found (for example on Windows, or on macOS without libfabric), LCI is not fetched and the LCI backend is left out.

An LCI installed in a system prefix is therefore not used by default. Before
this rule, CMake's default search took any LCI it found there over the pinned
one without a message, and a build linked an LCI from another branch.

Configuring prints one line saying which LCI was chosen, for example

```
-- LCI: <build>/_deps/lci-src, LCI 2.0.0-dev, fetched at 92c1b70c8f61856f21ad8e5670af6d1cb4a328af
-- LCI: /opt/lci/lib/cmake/LCI, LCI 2.0.0-dev-14fc08e, installed (named by LCI_ROOT=/opt/lci (environment)), not the pinned commit 92c1b70c8f61856f21ad8e5670af6d1cb4a328af
```

An installed LCI is compared with the pin through the commit hash at the end
of its `LCI_VERSION_FULL` (in its `lci_config.hpp`); when they differ, or the
installed LCI does not record one, configuring also prints a warning that the
combination is untested.

`LCI_DIR` is kept in the CMake cache. A value that reconverse's own search
found is dropped when the build directory is reconfigured, so removing
`LCI_ROOT` or the `CMAKE_PREFIX_PATH` entry goes back to the pinned LCI; an
`LCI_DIR` you passed stays until you remove it (`-ULCI_DIR`).

##### Portable LCI build

A fetched LCI follows the build host by default: LCI's bootstrap (LCT) links
the host's `libpmi`, `libpmi2` and `libpmix` when it finds them, LCI links
TCMalloc when the host has it, and LCI builds every network backend whose
library it finds (`ibv`, `ofi`). A build that is installed or copied to other
machines, such as a release package, then needs those libraries there too;
Slurm's `libpmi` and `libpmi2` also need that Slurm's `libslurm_pmi`.
`-DRECONVERSE_LCI_PORTABLE=ON` builds the fetched LCI without them:

- **PMI.** LCT builds its own PMI-1 and PMI-2 clients, which speak the PMI
  wire protocol and need no library. Under Slurm, start such a build with
  `srun --mpi=pmi2`; Hydra's `mpiexec` and LCI's TCP bootstrap also work.
  Launchers that serve only PMIx (`srun --mpi=pmix`, Open MPI's `mpirun`) and
  Slurm's `cray_shasta` plugin (the default `srun` on Cray systems, which sets
  `PMI_RANK` but neither `PMI_FD` nor `PMI_PORT`) do not reach the built-in
  clients: use `srun --mpi=pmi2` there, or leave the option off.
- **TCMalloc off** (`LCI_USE_TCMALLOC=OFF`). With a static LCI (the default),
  `-ltcmalloc` reaches the program's link line, so TCMalloc serves `malloc` for
  the whole program, not only LCI. With the option on the program uses the
  system allocator, or jemalloc with `RECONVERSE_USE_JEMALLOC`.
- **libfabric only** (`LCI_NETWORK_BACKENDS=ofi`). LCI's `ibv` backend links
  `libibverbs`, which a machine without InfiniBand often lacks; libfabric
  reaches InfiniBand and RoCE through its verbs provider where `libibverbs` is
  installed, and Ethernet through its `tcp` provider. Without libfabric
  (`OFI_ROOT`), the LCI backend is left out.

`LCI_OPTIMIZE_FOR_NATIVE` (`-march=native`) is off with or without the option.

A `-D` on the cmake line still sets any of these, for example
`-DLCI_NETWORK_BACKENDS="ibv;ofi"`, or `-DCMAKE_DISABLE_FIND_PACKAGE_PMIx=OFF`
to keep LCT's PMIx client. In a build directory configured without the
option, turning it on sets `LCI_USE_TCMALLOC` and `LCI_NETWORK_BACKENDS` where
they still have LCI's defaults; turning it off returns those that still have
the option's values to LCI's defaults.

Through Charm++, the option goes on the build line:
`./build charm++ reconverse-linux-x86_64 --with-production --with-cmake-args="-DRECONVERSE_LCI_PORTABLE=ON"`.

If LCI is autofetched, you can further customize the LCI build by passing additional CMake variables. Important ones include
- **`-DLCI_NETWORK_BACKENDS=[ofi|ibv]`** (`ibv;ofi` by default): explicitly select the LCI backend to be libfabric (ofi) or libibverbs (ibv). `ibv` should be used for Infiniband and RoCE clusters. `ofi` should be used for shared memory system (e.g. laptop) and slingshot-11 clusters.
- **`-DLCT_PMI_BACKEND_ENABLE_MPI=ON`** (Default: `OFF`): let LCI bootstrap with MPI.
- **`-DLCI_WITH_SHM=ON`** (Default: `OFF`): use POSIX shared memory communication through LCI. This is only enabled for small messages (data size 108 bytes or less)

##### LCW (MPI) Backend Options

* **`RECONVERSE_TRY_ENABLE_COMM_LCW`** (`ON` by default)
  Attempts to find an external LCW installation and enable the LCW backend.

* **`RECONVERSE_AUTOFETCH_LCW`** (`OFF` by default)
  Automatically fetches LCW from GitHub if no external installation is found.

* **`RECONVERSE_AUTOFETCH_LCW_TAG`** (defaults to a predefined commit hash)
  Specifies the Git commit hash, tag, or branch to use when fetching LCW.

* **`FETCHCONTENT_SOURCE_DIR_LCW`** (not set by default)
  Path to a local LCW source tree. If set, autofetch uses this local copy instead of fetching from GitHub.

* **`LCW_FETCH_LCI_TAG`** (defaults to `RECONVERSE_AUTOFETCH_LCI2_TAG`)
  The LCI commit that a fetched LCW fetches and builds when no LCI is found, for example with `RECONVERSE_TRY_ENABLE_COMM_LCI2=OFF`. When Reconverse fetches LCI itself, LCW uses that LCI.

LCW needs its MPI backend for the default `+lcw_backend mpi`; it has it whenever CMake finds MPI when LCW is configured. LCW also builds its LCI backend when LCI is present: `+lcw_backend lci` selects it. `+lcw_backend auto` selects MPI when LCW has it (the environment variable `LCW_BACKEND_AUTO` overrides). An unknown name ends the run with a message.

##### MPI interoperation over LCW

With `+backend lcw` (and LCW's MPI backend, the default), Reconverse can run inside a program that owns MPI, with its messages carried by that MPI library. The program initializes MPI, checks `CmiInteropMpiTransport(argv)`, calls `CmiInteropSetMpiComm(MPI_Comm_c2f(comm))` and then `ConverseInit`. Charm++'s `CharmLibInit` and `CharmMpiMain` do this.

- Process `i` of the run is rank `i` of `comm`, an intracommunicator that need not be `MPI_COMM_WORLD`: the run has the processes of `comm` and no others. `ConverseInit` duplicates `comm`, so the program may free it once `ConverseInit` has returned, not before.
- The program and Reconverse must be built with the same MPI library: the handle is written by the program's `MPI_Comm_c2f` and read by Reconverse's `MPI_Comm_f2c`.
- Reconverse neither initializes nor finalizes MPI, and uses no PMI or TCP bootstrap of its own.
- Thread level: every PE sends and polls from its own thread, so a process with several PEs needs `MPI_THREAD_MULTIPLE`. With one PE per process Reconverse and LCW start no thread, and only the thread that calls `ConverseInit` calls MPI: any level will do, plain `MPI_Init` included, if that thread initialized MPI, and `MPI_THREAD_SERIALIZED` is needed otherwise. `ConverseInit` aborts on its own thread, before it starts a PE thread, naming both levels, if MPI provides less.
- MPI and Reconverse share MPI's progress engine: a message already handed to MPI is delivered while its sender is blocked in an MPI call. With the LCI backend beside MPI it is not, if it needs the sender's progress (a rendezvous).
- In a run of two or more processes, `CmiAbort` ends the job with `MPI_Abort(MPI_COMM_WORLD, 1)`, also without interop. A one-process run closes the backend at startup, so its `CmiAbort` ends only that process; a program that runs it inside a larger MPI job sets an abort hook (`CmiSetAbortHook`) that calls `MPI_Abort`.

## Run Reconverse

The example executables are located in the build/test/<program_name> folders. You can run them with `mpirun`, `srun`, or `lcrun` depending on your system configuration.

A single process can also be started directly (`./program +pe 4`), also in a
shell inside a Slurm job, such as a batch script or an interactive session.
A job of one process does not start LCI or open the network, so it also runs
on a machine that has no network LCI can use (no RDMA device and no libfabric
provider), where LCI's initialization stops with "No available network backend
found". A job of several processes that has no network still stops there.
When a launcher started several processes but each runs as a job of one, the
first process prints a warning: they run as separate copies of the program.
That happens with `+backend none`, with a build without a network backend, and
under a launcher whose PMI service LCI's bootstrap does not reach: Open MPI's
`mpirun` when LCI was built without PMIx, or Slurm's `cray_shasta` plugin (the
default `srun` on Cray systems) when LCI was built without Cray's PMI library.
Under Slurm, `srun --mpi=pmi2` serves LCI's own PMI-2 client.
With an LCI older than 8d0be6b (uiuc-hpc/lci#223), such as a separately
installed one, a process started that way waits at startup forever: LCI's
bootstrap took the job's `SLURM_NTASKS` to mean that many processes had been
launched without a PMI service. With such an LCI, start it with `srun -n 1`, or
set `LCT_PMI_BACKEND=local`.

InfiniBand and RoCE need memory that the NIC can lock (`ulimit -l`); LCI
registers its packet pool, 512 MB by default (`LCI_ATTR_NPACKETS` ×
`LCI_ATTR_PACKET_SIZE`), on each device. A job of several processes raises its
soft locked-memory limit to the hard limit before LCI starts: Slurm passes on
the soft limit of the submitting shell, often 8 MB. If any process is on a host
with an RDMA device and its hard limit is below that, every process runs LCI
over libfabric's tcp provider (`LCI_ATTR_BACKEND=ofi`, `FI_PROVIDER=tcp`), and
the first prints a warning. An LCI without the ofi backend, or a run with
`LCI_ATTR_BACKEND=ibv`, stops there instead, with the same advice. To use
InfiniBand, raise the hard limit (for processes started over ssh, `memlock` in
`/etc/security/limits.d`). A process with `FI_PROVIDER` set keeps that provider; libfabric
reads it once, so with MPI interoperation, where MPI may start libfabric
first, setting it here may have no effect. See
[doc/internals/comm-backend.md](doc/internals/comm-backend.md), "Locked memory".

### Running the tests

`ctest --test-dir build` runs the tests; the multi-process ones go through
`RECONVERSE_TEST_LAUNCHER` (`mpirun` by default). Tests with the label
`samehost` check the shared-memory path between processes (`+ipc`) and need
all of a test's processes on one host. On a site whose launcher may place
them on several hosts, run `ctest -LE samehost`: a `samehost` test run across
hosts aborts or fails, and most of them print that advice.

### Runtime Options
- **`+pe <num>`**: specify the total number of PEs across all processes. **`+ppn <num>`** (or `++ppn <num>`, the classic spelling) and **`+p <num>`** give the number of PEs per process instead; give at most one of the three (default: one PE per process).

  `+p` is per process, unlike classic Charm++ under charmrun, where it was the total. In a run of several processes, process 0 therefore prints a line after the startup line, for example `Reconverse> +p 32 means 32 PEs per process (128 in all); for 32 in total, use +pe 32.`; the `+pe` advice is left out when `+pe` would refuse that number. `++quiet` omits the line. The classic layout options `oneWthPerHost`, `oneWthPerSocket`, `oneWthPerCore`, `oneWthPerPU`, `auto-provision` (or `autoProvision`), `processPerHost`, `processPerSocket`, `processPerCore`, `processPerPU` and `numHosts`, spelled with `+` or `++`, and charmrun's sizes `++p`, `++n`, `++np`, `+n` and `+np`, stop the run at startup like the other size errors: process 0 prints `Error:` and the option to use instead, and every process exits with status 1.
- **`+thread_queue_max <num>`**: with `+old-scheduler`, after this many consecutive messages taken from the PE's thread queue (the queue other PEs and the network push into), one message from the PE's priority queue runs if there is one, so a stream from outside cannot starve the PE's own queued work (default 16).
- **`+thread_queue_per_producer`**: give each PE's thread queue, and its urgent queue, one sub-queue per producer (moodycamel's `ConcurrentQueue`, the queue before #271) instead of the default single FIFO that every producer shares. Taking a message then walks every PE that has ever pushed to this one, so delivery slows down as the PEs per process grow, while the default queue costs the same with any number of producers. Kept for comparison, and for many-to-one traffic from producers in different NUMA domains: with 8 PEs per process spread one per NUMA domain on a Delta node, it delivered 1.3x faster than the default. With more PEs than cores (a laptop, a CI runner, `+pe` above the core count), a producer descheduled between taking its slot in the default queue and storing its message holds back every later message to that PE until it runs again, where with sub-queues only its own messages wait. On a 128-core Delta node with 256 unpinned PEs the default queue was still the faster one: `thread_queue_order` took 0.7–1.1 s against 5.2–7.3 s, and ping-pong latency varied up to tenfold from run to run with both. In the default queue, a push that crosses a segment boundary (one in 1024) waits for the producer that links the next segment, and the pushing thread waits with it: when that thread is inside a network completion, it holds the backend's progress lock meanwhile, so with more threads than cores the process's network delivery can stop for up to a time slice. Not a deadlock.
- **`+node_queue_max <num>`**: the default scheduler runs node-level messages (the node queue, and node priority queue messages whose priority is at least as high as the PE's own next message) ahead of the PE's own queued work, and `+old-scheduler` runs the node queue ahead of it and takes the node priority queue whenever its lock is free; after this many node-level messages in a row, one of the PE's own messages runs if there is one, so a stream of node messages cannot starve it (default 16).
- **`+setcpuaffinity`**, **`+pemap <list>`**, **`+showcpuaffinity`**: bind each PE to a CPU, chosen by the runtime or listed; print where each PE went. See [CPU affinity](#cpu-affinity-setcpuaffinity-pemap).
- **`+backend <lci|lcw>`**: select the communication backend at runtime. If not specified, Reconverse will use the first available backend in the order of LCI, LCW.
- **`+ipc`** / **`+noipc`**: send messages between processes that share a host through shared memory instead of the communication backend. Off by default; see [Shared-memory IPC](#shared-memory-ipc-ipc).
- **`+ipcmode <auto|shm|xpmem>`**: pick the mechanism backing the shared-memory pool. Implies `+ipc`. `auto`, the default, is `shm`.
- **`++ipcpoolsize <bytes>`**: size of each process's shared-memory pool. By default, 512 KiB for each PE of the host's other processes, and at least 8 MiB (see [Memory use](doc/internals/shared-memory-ipc.md#memory-use)).
- **`++ipccutoff <bytes>`**: largest message the pool will carry. Messages above it go over the communication backend. Defaults to 32 KiB, or to a bin below `poolsize / 25` when that is smaller. At most 1 MiB; a larger value is capped there, with a notice.
- **`+counter_table <num>`**: the most counters (`CmiCounterCreate`) a PE may have at once; at most and by default 65536. See [Regions and counters](#regions-and-counters-conv-regionh).
- **`+put_message_max_bytes <num>`**: a `CmiPut` to another process of at most this many bytes travels as one message carrying the data and the signal, a larger one as a put with signal. Default 0 where the put with signal is one network operation (InfiniBand, cxi with native `fi_writedata`), and, where LCI emulates it with a write and a message (cxi otherwise), the most data whose message, with its 72-byte header, fits the backend's eager limit (LCI's buffer-copy size; 8044 bytes for 8116): there a put that fits one eager message is quicker as that message.
- **`+region_arena_bytes <num>`**: with `+ipc`, where the process shares its host with another, `CmiRegionAlloc` takes regions from a shared-memory arena of this many bytes of address space, which the host's other processes map and copy into directly; pages are allocated when first touched (on Linux, reserved in `/dev/shm` when the region is allocated). Default 256 MiB; 0 for no arena. A region that does not fit, or whose memory `/dev/shm` cannot hold, is ordinary memory, which those processes reach through the network. See [Regions and counters](#regions-and-counters-conv-regionh).
- **`+region_verbose`**: say how a `CmiPut`, `CmiGet` or `CmiSignal` to another process travels, the first time each way is used, and every time a shared-memory way is not used where it could have been (without it, each kind of such failure is reported once, in every build).
- **`+region_device_ipc on|off`**: with `+ipc`, whether a device put or get from a process of the owner's host copies through a CUDA or HIP IPC mapping (on, the default) or goes through the network (off, for comparisons).
- **`+nocopy_device_reg_cache <num>`**: the network registrations of device buffers used by the zero-copy API (`nocopydevice`, `CkDeviceBuffer`) that a process keeps between transfers, one per allocation, covering every buffer inside it (default 1024, 0 for none). An entry is checked against the driver's id of the allocation at every use, so memory that was freed and allocated again is registered again.
- **`+nocopy_device_reg_whole_max_mb <num>`**: the largest device allocation, in MiB, that one of those registrations covers whole; a buffer in a larger allocation gets a registration of its own, kept the same way, which later buffers it covers reuse. Default 2048.
- **`+region_device_reg_cache <num>`**: the network registrations of device allocations used as sources of device puts and destinations of device gets that a process keeps, one per allocation; beyond this the least recently used one with nothing in flight is deregistered. Default 1024.
- **`+region_destroy_report_s <seconds>`**: a `CmiRegionDestroy` or `CmiCounterDestroy` still waiting after this long prints one line to stderr saying what it waits for (a process that has not detached, contributions that have not landed, regions not yet destroyed). Default 30; 0 turns it off.
- **`+msg_free_history <N>`**: in builds with error checking (`RECONVERSE_ERROR_CHECKING`), each PE holds the last N messages it freed out of reuse (default 64; 1 to 65536; a message over 64 KiB is not held) and records where each was freed, so that a duplicate free of one aborts with the stack of the first free as well as its own. Without the option those builds still abort on a duplicate free, and on sending a freed message or receiving a freed shared-memory (IPC) block, while the message is among the last 64 its PE freed. Production builds have neither and leave the option in argv. See [Duplicate frees of messages](doc/internals/message-free-checks.md).
- **`+randomized_msgq`**: run messages in a uniformly random order, for shaking out message-order races. See [Randomized message order](#randomized-message-order-randomized_msgq). Cannot be combined with `+old-scheduler`.
- **`+randomized_seed <N>`**: base seed for `+randomized_msgq`. Defaults to a value taken from the wall clock; the startup banner prints the seed in use.
- **`+glibc_tuned_malloc`**, **`+noglibc_tuned_malloc`**: on glibc systems, raise glibc's malloc thresholds at startup (`mallopt`: mmap threshold 32 MB, trim threshold 32 MB, top pad 32 MB) and print `Reconverse> glibc malloc tuned: ...`. On by default for processes of 8 or more PEs; `+glibc_tuned_malloc` turns it on for any process, `+noglibc_tuned_malloc` (also spelled `+no_glibc_tuned_malloc`) off. A setting that the environment gives (`GLIBC_TUNABLES` or glibc's `MALLOC_*_` variables) is kept. Accepted and ignored on other C libraries and with `RECONVERSE_USE_JEMALLOC`. See [glibc malloc tuning](#glibc-malloc-tuning-glibc_tuned_malloc).
- **`+nomempool_remote_free`**: with the LCI backend, a PE that frees a message from another PE's pool (a receive buffer another thread polled in, or a message another PE allocated) takes that pool's lock, as before. By default it instead pushes the block on a lock-free stack that the owner empties under its own lock the next time it allocates or frees one of its own blocks. `+mempool_remote_free`, the flag that turned this on before it was the default, is still accepted.
- **`+lci_max_rdv_sends <num>`**: with the LCI backend, the most messages above LCI's buffer-copy limit (8116 bytes at the default 8 KiB packet) that a process keeps in flight. Each such message goes by LCI's rendezvous protocol and holds a packet of the pool receives are posted from until it completes; without a limit, a process sending many of them at once could take every packet and hang, unable to receive the replies that would release them (issue #257). Further ones wait in the queue described under [Sends that LCI cannot take at once](#sends-that-lci-cannot-take-at-once), and the PE carries on. Default: half of the LCI packets (`LCI_ATTR_NPACKETS`) that the preposted receives do not take, 30720 with one device and the default pool.
- **`+lci_poll_yields_to_mr`** / **`+nolci_poll_yields_to_mr`**: with the LCI backend, while a PE registers or deregisters memory on a device (a zero-copy buffer, a message-pool block, or a get or put from unregistered memory of more than LCI's buffer-copy limit, 8116 bytes at the default packet size, which LCI registers itself), the other PEs leave that device unpolled; once it has gone unpolled for 1 ms, one poll goes ahead and the wait starts over. On by default on macOS with the OFI backend, off elsewhere. The libfabric providers take the lock a poll holds to register memory (tcp: the domain's progress lock; cxi: the endpoint's), and on macOS a PE polling in a loop took it back before the registering PE woke up: a two-process zero-copy example with two PEs per process ran 60-142 s instead of 1.4 s (issue #346). No such wait was seen on Linux, in reconverse's CI. With `+lci_send_stats`, each process prints at exit how many polls were skipped.
- **`+lci_post_tries <num>`**: with the LCI backend, how many times a send is offered to LCI, with a poll of the network in between, before it is queued, and how many times a send that joins a destination's queue polls the network to let the queue drain (default 4). In programs that do not send faster than their destinations receive, LCI takes nearly every send at the first attempt, so the value matters only for a destination that is behind or not receiving: each send to it then costs about 0.4 microseconds per try (measured on Anvil, InfiniBand and the libfabric shm provider). Values from 1 to 64 make no measurable difference to throughput. A very large value (8192) holds a PE that sends faster than its destination receives back to the destination's pace, as retrying without limit did: fewer unsent messages are in memory at once, which matters when the message pool would otherwise have to grow (a newly registered 64 MB pool block costs about 14 ms on InfiniBand), and a send to a destination that is not receiving waits correspondingly longer. See [Sends that LCI cannot take at once](#sends-that-lci-cannot-take-at-once).

### Sends that LCI cannot take at once

With the LCI backend a send (`CmiSyncSendAndFree` and the other send calls, and the zero-copy get and put) returns whether or not the network can take the message now. LCI refuses an operation when it has no room for it: its send queue or packet pool is used up, typically because the destination process is not polling the network (it is in a long handler, or blocked inside another library such as an MPI collective). The backend offers the operation to LCI `+lci_post_tries` times, polling the network in between; if LCI still refuses, the backend keeps the operation in a queue for that destination process, and the PE goes on with its work. Whenever a PE of the process polls the network (every scheduler loop does, and so does every send), queued operations are offered again, oldest first for each destination.

- **Order.** An operation for a destination that has queued operations joins the queue behind them, so messages one PE sends to one destination process are handed to the network in the order they were sent. A destination that does not drain delays only its own queue, with one exception: the limit on rendezvous-size sends in flight (`+lci_max_rdv_sends`, default 30720) is one count for the whole process. A rendezvous-size send that finds the limit reached is queued for its destination, and every later send to that destination, small ones included, waits behind it. If the sends in flight are held by one destination that does not poll, sends to every other destination that reached the limit wait until that one takes its messages. A rendezvous-size send to a destination with nothing queued is posted at once if a place is free, so it can take a place ahead of an older one waiting in another destination's queue.
- **Memory.** The queues have no size limit. A queued message is the buffer the sender allocated and nothing more (it is not copied), so a PE that keeps sending to a process that does not receive accumulates its own unsent messages; beyond the `+lci_post_tries` polls per send, nothing slows the sender down. This is what an MPI program sees with `MPI_Isend`. A queued message is kept by pointer and its bytes are read when it is finally posted, so a buffer given to the backend must not be changed, or stamped with another destination and sent again, until the send's completion handler has run, whatever its size. Converse's own send calls obey it (`CmiSyncSend` sends a copy, and the `AndFree` calls give the buffer up); it concerns code that keeps using a buffer it has sent.
- **Exit.** `ConverseExit` hands the queued operations to the network, and waits for the rendezvous-size sends in flight, before the processes synchronize to exit. If the destinations take nothing for 60 seconds, the process prints how many operations and bytes remain and for which destinations, and goes on exiting; the polls during the rest of the exit sequence can still post them. What is left when the backend shuts down is dropped, with a line that says how many messages, gets and puts. `CmiAbort` does not try to send them. Before it releases its registered buffers, the backend of each process polls until LCI reports nothing it posted still pending (messages, rendezvous transfers, gets, puts and puts with signal) and its queue is empty, and then waits at a barrier for every other process: a get or put to a buffer its owner has already released fails (AWS efa aborts; the tcp provider fails the transfer). A program that exits without waiting for its last gets or puts therefore exits normally. One limit remains: writes with immediate data (a put with signal on a network with native write with immediate data, and the last part of a rendezvous message where LCI writes it that way) are not waited for, since their local completion means only that the source may be reused (LCI does not ask for delivery completion for them, LCI #247). The peer can therefore release the target registration before such a write has arrived: on efa and cxi, and on tcp or InfiniBand too unless one device is used (`+lci_ndevices 1`; the barrier runs on the first device, while a put with signal uses the target buffer's device and a rendezvous message the sending PE's) and the two processes exchange a message directly in LCI's barrier, which is a dissemination barrier, so that holds for 2 or 3 processes and not for every pair of 4 or more. Closing this needs LCI to report delivery for those writes.
- **Returning from the scheduler to the program (library mode).** When a scheduler pass ends and control goes back to the program (`StartInteropScheduler`, which Charm++'s `CharmLibInit`, `StartCharmScheduler`, `CharmInit` and `CharmFinishInit` end with), rank 0 first polls the network and posts from the queues until nothing is queued and no rendezvous-size send is in flight, and only then returns. No handler runs meanwhile; arriving messages wait in the PE queues for the next pass. Without this, a process with one PE that goes from the scheduler into MPI stops polling, and a message still in its queue (or a rendezvous-size message whose data it has yet to write) would not move until the next pass. This matters for the broadcast that ends the pass, which each process forwards to its children in the process tree: a child that never receives it never leaves its scheduler.
  - **The rule this relies on.** Every message sent in a pass must have been received by its destination before that destination's pass ends. Then all that can still be held when a process leaves its pass is the forward of the pass-ending broadcast to children that are still in their schedulers, polling, and the wait ends. A pass ended by quiescence detection satisfies the rule. A pass ended by a reduction satisfies it only for the messages each receiver needed before it contributed: a message sent after its sender contributed (the boundary data of the next iteration, say) can still be on its way when the reduction completes and the pass ends. Classic Charm++'s MPI layer without SMP requires the same: at the end of each pass it waits until every `MPI_Isend` of the process has completed and then calls `MPI_Barrier` (`LrtsDrainResources`).
  - **A program that breaks the rule** has a send outstanding for a process that has already gone back to the program. If that process has one PE it no longer polls, and the sender waits here for as long as that lasts, which is forever if that process waits in an MPI collective for the sender. Every 60 seconds without an operation taken, the waiting process prints the queue line, which names the destination processes of the queued operations and of the rendezvous-size sends in flight. The wait has no time limit because a child that is slow to poll (it is still in a long handler) must still get the pass-ending broadcast; giving up would leave it in its scheduler.
  - **Only destinations with one PE are exposed.** With more than one PE per process the other PEs keep polling and posting while rank 0 is in the program (with `+lci_ndevices` above 1, each only on its own device, so a device that only rank 0's thread polls is not polled meanwhile).
  - **The initialization pass of `CharmInit`/`CharmFinishInit`** does not end at one point for all processes: each PE leaves it when it has its readonly data and group creations. A message a mainchare constructor sends to a process that has already left the pass keeps the sender's rank 0 here until that process starts its next pass, if the network cannot take it or it is of rendezvous size.
  - After `ConverseExit` (return-on-exit mode) this step is skipped: `ConverseExit` has done it, with the 60-second limit described under Exit.
- **Seeing it.** With `+lci_send_stats`, each process that queued anything prints one line (to stderr) at exit, and at most one every 10 seconds while it has operations queued: the operations and bytes queued now and for which destination processes, the operations and bytes that have waited in a queue since the start, the largest number queued at one time (all destinations together), and the rendezvous sends in flight and their destination processes. A process that queued nothing prints nothing. With `+lci_poll_yields_to_mr` in effect, each process also prints at exit how many polls were skipped while memory was registered. Each process also prints at exit how many local completions (of its sends, gets and puts) ran while it waited for the network to drain, and how many after that wait (during the barrier or the shutdown of the devices; 0 is expected). With the option, signal `SIGUSR2` also makes a process print the same line once, from its next poll of the network, for a run that appears stuck (`scancel -s USR2 <jobid>` signals every process of a Slurm job step). The handler is installed only with `+lci_send_stats` and only if `SIGUSR2` still has its default action; the backend puts the default action back when it shuts down. Without the option the signal keeps its default action, which ends the process.
- **A PE that stays in a handler** after sending (in a long computation, or blocked in an MPI call made from the handler) and makes no further send leaves its queued messages unsent until some PE of its process polls.

### glibc malloc tuning (`+glibc_tuned_malloc`)

Messages are allocated by one thread and freed by another. With glibc's
default thresholds, freed message memory is returned to the OS (munmap of
large blocks, trimming of heap tops) and faulted back in on the next
allocation, and with many PEs in one process the faults and munmaps serialize
on the process's memory-map lock. glibc's thresholds are also dynamic: they
follow the largest mmapped block the process has freed so far, so the same
program can trim and refault its heaps every step in one runtime and not in
another. The tuning keeps that memory in the process instead. It sets, with
`mallopt`:

- mmap threshold 32 MB: smaller blocks come from glibc's heaps, not from mmap;
- trim threshold 32 MB: the top of a heap is not given back below that;
- top pad 32 MB: the extra memory glibc takes when it grows a heap, and keeps
  at the top when it gives memory back.

The top pad is what keeps the memory of a burst of messages in the process: a
trim returns only what lies above the pad, so the next burst reuses resident
pages. NAMD below ran as fast, with at most one page fault per step, with any trim
threshold from glibc's default to 1 GB; 32 MB gives back more of what a PE
freed.

It is on by default for processes of 8 or more PEs, whichever of `+p`, `+ppn`
and `+pe` sets their number; `+noglibc_tuned_malloc` (or
`+no_glibc_tuned_malloc`) turns it off, and `+glibc_tuned_malloc` turns it on
for a process of any size. Startup prints `Reconverse> glibc malloc tuned: ...`
with the values set. Builds with `RECONVERSE_USE_JEMALLOC` do no tuning.

**Settings from the environment.** A setting that the environment gives,
in `GLIBC_TUNABLES` (`glibc.malloc.mmap_threshold`,
`glibc.malloc.trim_threshold`, `glibc.malloc.top_pad`) or in glibc's
variables `MALLOC_MMAP_THRESHOLD_`, `MALLOC_TRIM_THRESHOLD_` and
`MALLOC_TOP_PAD_`, is kept; the tuning sets the others, and the startup line
names the ones it left. Other malloc tunables do not change the tuning. Once
any of the three is set, by the tuning or by the environment, glibc's dynamic
thresholds are off.

**Memory.** The memory kept raises the resident set. glibc gives each thread
but the main one heaps of 64 MB, and unmaps an empty heap only if the heap
before it has at least the top pad free at its end. A pad of 64 MB or more
would therefore keep every heap a PE ever filled, and the process would hold
the sum of the PEs' own peaks. With 8 PEs that in turn allocate, touch and
free 400 MB in blocks of 64 KB (900 KB), the peak resident set was 660 (470)
MB with glibc's defaults and 890-950 (760) MB tuned, on x86 and on Grace;
with a trim threshold of 1 GB it was 1450 (1250) MB, and a top pad of 256 MB
gave 3220 (3250) MB.

**Multi-process runs with LCI.** Messages under 16 MB come from each PE's
message pool, whose blocks are mmapped with or without the tuning, so the gain
there is smaller than within one process, while the memory cost remains.

Measured on Anvil, 2 nodes, one process per node, with a top pad of 256 MB,
against reconverse without the tuning:

| Application | Speedup | Peak RSS |
|---|---|---|
| FoF3 | 1.65x | 1.07x |
| ChaNGa | 1.31x | 1.05x |
| Task Bench | 1.14x | 1.02x |
| SSSP | 1.36x | 2.19x |

NAMD (ApoA1) on one 72-core NVIDIA Grace socket, one process, with a Colvars
input that broadcasts a 0.9 MB result to every PE each step (ms per step,
median of 3, and peak resident set):

| Colvars input | Without the tuning | Tuned | Charm++ 8.1.3 |
|---|---|---|---|
| none | 4.73, 656 MB | 4.70, 798 MB | 4.68, 653 MB |
| coordination number | 8.91, 772 MB | 6.96, 1487 MB | 7.15, 1140 MB |
| radius of gyration | 8.95, 858 MB | 6.51, 1576 MB | 6.57, 1186 MB |

### CPU affinity (`+setcpuaffinity`, `+pemap`)

Binding needs a build with hwloc (`RECONVERSE_ENABLE_CPU_AFFINITY`), on Linux
or Windows.
`+pemap <list>` binds PE k to the k-th CPU of the list, in the format the
Charm++ manual describes, and implies `+setcpuaffinity`. `+showcpuaffinity`
prints the CPU each PE was bound to.

Without `+pemap`, `+setcpuaffinity` chooses each PE's CPU:

- **A process started on some of its host's CPUs** places its PEs within them.
  Those CPUs are the mask the process starts with, as `srun --cpu-bind`,
  `taskset`, `numactl` or `mpirun`'s binding set it. Processes on one host
  started on the same CPUs divide them: `srun --cpu-bind=sockets`, Open MPI's
  socket binding of more than two processes, and `taskset` around a launcher
  all start several processes on the same CPUs. Within the mask, each PE gets
  a core of its own.
- **If those CPUs are on fewer cores than the PEs** (of the process, or of all
  the processes started on them), following the mask would put several PEs on
  one core. The PEs are then placed as if the processes were not bound. Two
  common launches lead here. Open MPI's `mpirun` binds each process to one
  core when it starts two or fewer. And a library that binds the main thread
  before `ConverseInit` (an OpenMP runtime with `OMP_PROC_BIND=true`, or
  `MPI_Init` on a network that binds) leaves the mask at one CPU or one core.

  A core counts once however many of its hardware threads the mask holds, so
  a process bound to one core of a host with 2 hardware threads per core
  falls back with `+pe 2`, rather than putting both PEs on that core. The
  cost: a mask of 8 cores with 2 hardware threads each takes up to 8 PEs, and
  with `+pe 16` the PEs are placed as if the process were not bound. To put
  one PE on each hardware thread of the mask, list its CPUs with `+pemap`.

  Placed as if not bound, two runs on one host choose the same CPUs: for
  example, `taskset -c 0-15` and `taskset -c 16-31` on 8 cores of 2 hardware
  threads each, both with `+pe 16`. Give each run its CPUs with `+pemap`.
- **A process that may use every CPU of its host** is placed as before: when
  several processes share a host with more than one package, each process is
  given a package in turn and its PEs are spread over that package; otherwise
  the PEs of the host are spread over all its CPUs.

When process 0 was started on some of its host's CPUs, PE 0 prints one line
about it and the processes on its host started on the same CPUs: whether their
PEs were placed within those CPUs or as if not bound. `+showcpuaffinity` shows
where every PE went.

The mask is read before `ConverseInit` starts the PE threads, after it has
undone any binding the network layer made while it was being opened (#320).

Not handled:

- Masks that overlap without being equal, or a bound process beside an unbound
  one on the same host. Each process keeps to its own placement, so PEs of two
  processes can share a CPU.
- Processes started on different hardware threads of one core
  (`mpirun --map-by hwthread --bind-to hwthread`, or `taskset -c 0-15:2`
  beside `taskset -c 1-15:2`). They are different groups, each fits its own
  threads, and their PEs share cores, as the launcher asked; placed as if not
  bound, they would have had cores of their own.
- Groups on one host that decide differently. A group that falls back is
  placed over the whole host, counting the processes of groups that kept
  their mask, so PEs of the two can share a CPU. This needs masks with
  different numbers of cores, or different numbers of processes on masks of
  the same size, on one host (`--cpu-bind=mask_cpu` lists, a rankfile, or
  `taskset` per process).
- `+partitions`: processes are grouped within their own partition only, so
  processes of two partitions started on the same CPUs choose the same CPUs,
  as before (charm#1000).

## Shared-memory IPC (`+ipc`)

Two processes on the same host do not need the network to talk to each other.
With `+ipc`, every process maps a pool of shared memory into each of its
peers' address spaces, and `CmiSyncSend*`/`CmiSyncNodeSend*` to a peer process
on the same host copy the message straight into that peer's pool instead of
handing it to LCI or MPI. Nothing about the messaging API changes: a message
that arrives through the pool is indistinguishable from one off the network,
down to the destination field in its header, and the same handler runs.

This is off by default, so a run that does not ask for it behaves exactly as
before. Turn it on with `+ipc`:

```
$ srun -n 4 ./reconverse_ping_ack +pe 8 +ipc
```

Messages fall back to the communication backend, per message, whenever the
pool cannot carry them: the destination is on another host, the message is
larger than `++ipccutoff`, or the destination's pool is full. A program
therefore never has to know whether IPC is on.

A pool fills for good, not for a moment. A freed block goes back only to the
PE that allocated it, so once a process's pool has been cut into blocks, a
sender with no freed block of the right size there uses the network for its
messages to that process. The first such send in a process prints a notice,
and `CmiIpcPoolFullSends` counts them; `++ipcpoolsize` raises the size. See
[Memory use](doc/internals/shared-memory-ipc.md#memory-use).

### Mechanisms

* **`shm`** — POSIX shared memory (`shm_open`/`mmap`). Needs nothing beyond a
  working `/dev/shm`, so it is the fallback everywhere.
* **`xpmem`** — [XPMEM](https://github.com/hpc/xpmem), which maps one process's
  private memory into another's, avoiding the shm file entirely. Must be built
  in with `-DRECONVERSE_ENABLE_XPMEM=ON` (point CMake at a non-standard
  install with `-DXPMEM_ROOT=<prefix>`), and needs the `xpmem` kernel module
  loaded at run time. Asking for it on a host without `/dev/xpmem` is an
  error rather than a silent fallback.
* **`auto`** (the default) — `shm`, even where xpmem is built in and
  available. On Frontier xpmem was never faster than `shm`, and with the two
  processes on different NUMA domains it was 1.3x slower at 2 KiB and
  1.5-1.7x slower from 8 KiB up (see the Frontier table below). Both copy a message once, but they put the pages
  in different places. A POSIX shm page goes to the NUMA domain of the process
  that first writes it, and for a block that is the sender, so the sender's
  copy stays local. Every page of an xpmem segment goes to its owner's domain,
  the receiver, so every send writes to memory on another domain.

### What it buys

`tests/orig-converse/pingpong`, two processes with one PE each on one NCSA
Delta CPU node, LCI over Slingshot-11 as the backend, 1000 round trips per
size (one-way microseconds):

| message | backend | `+ipc` | speedup |
| ------: | ------: | -----: | ------: |
|     8 B |    3.42 |   0.76 |    4.5x |
|    32 B |    3.21 |   0.77 |    4.2x |
|   128 B |    3.72 |   0.75 |    4.9x |
|   512 B |    3.86 |   0.76 |    5.1x |
|    2 KiB |   4.38 |   1.01 |    4.4x |
|    8 KiB |  14.86 |   2.26 |    6.6x |
|   32 KiB |  15.39 |   6.53 |    2.4x |
|  128 KiB |  21.07 |  24.65 |    0.85x |

The pool wins by a wide margin up to tens of kilobytes and loses past that,
and what it loses to is its own copy. Carrying a message costs one memcpy:
the sender copies it into a block in the destination's segment, and the
receiver takes delivery of that block where it lies. That cost grows with the
message. The backend's does not, in the same way -- the jump from 4.38 to
14.86 us between 2 and 8 KiB is LCI switching from eager to rendezvous, and
past that point it transfers out of the registered mempool `CmiAlloc` already
hands it, so the bytes move by DMA with no CPU copying them. Once a message
is large enough, one memcpy of it costs more than LCI's fixed handshake.

It is *not* that LCI's on-host path is itself shared memory. If it were, 8
bytes would not cost 3.42 us; that is not the price of a memcpy.

The default cutoff is 32 KiB, the largest size measured here at which the
pool still wins, so a default run takes the slower path for nothing in this
table. That makes it a conservative floor rather than a tuned value: the
crossover is somewhere between 32 and 128 KiB here, and elsewhere on another
machine or backend, so a program that moves a lot of 64-128 KiB messages
between processes on a host may do better with `++ipccutoff 131072`. Measure
before raising it.

The same pingpong on one OLCF Frontier node (AMD EPYC 7A53, four NUMA
domains of 16 cores, eight cores to an L3), LCI over Slingshot-11
(CXI) as the backend, `++ipccutoff 1048576` so that the pool carries every
size, one-way microseconds, median of three runs of 10,000 round trips. The
backend's time does not depend on where the two processes sit.

| message | backend | `shm`, same L3 | `shm`, same NUMA domain | `shm`, other NUMA domain | `xpmem`, other NUMA domain |
| ------: | ------: | -----: | -----: | -----: | -----: |
|     8 B |    2.63 |   0.39 |   0.72 |   0.78 |   0.77 |
|   512 B |    3.34 |   0.42 |   0.74 |   0.86 |   0.86 |
|   2 KiB |    3.71 |   0.46 |   1.02 |   1.11 |   1.42 |
|   8 KiB |   14.41 |   0.83 |   2.02 |   2.22 |   3.29 |
|  32 KiB |   16.40 |   2.07 |   5.11 |   6.02 |   9.34 |
| 128 KiB |   27.67 |   6.61 |  17.81 |  21.26 |  31.29 |
| 256 KiB |   43.36 |  12.57 |  35.23 |  39.94 |  66.23 |
| 512 KiB |   75.15 |  18.17 |  68.89 |  82.35 | 132.20 |

(Cores 1 and 2, 1 and 9, and 1 and 57.) `xpmem` was within 5% of `shm` at
every size in the first two placements, so only its NUMA-crossing column is
shown. The same-L3 column is a best case: the pingpong reuses one block per
size, which stays in the shared cache.

With `shm` the pool beats the backend at every size up to 256 KiB wherever
the two processes sit. Across NUMA domains the crossover lies between 256 and
512 KiB, and within one domain it lies above 512 KiB. That is well past
Delta's, so on Frontier the 32 KiB default sends messages above 32 KiB and up
to 256 KiB over the backend although the pool would be 1.1x (256 KiB, other
NUMA domain) to 6x (64 KiB, same L3) faster, and `++ipccutoff 262144` is
worth measuring for a program that sends many of them. The default stays at 32 KiB because it
has to be safe on Delta, where the pool already loses at 128 KiB.

### Querying it from a program

```c
int CmiIpcEnabled(void);          /* is the pool up? */
const char *CmiIpcImplName(void); /* "posixshm", "xpmem", or "none" */
int CmiIpcNumPeers(void);         /* processes on this host, this one included */
long CmiIpcMessagesSent(void);    /* messages this PE put into the pool */
long CmiIpcMessagesReceived(void);/* messages this PE took out of it */
long CmiIpcPoolFullSends(void);   /* sends this PE made over the network
                                     because the destination's pool was full */
size_t CmiIpcPoolBytesUsed(void); /* bytes of this process's pool cut into
                                     blocks so far */
```

`tests/ipc` uses these to check that traffic really took the pool.

The PE thread queue has a counter of the same kind:
`CmiThreadQueueSegmentCounts(urgent, &allocated, &recycled)` gives the 1024-message
segments this PE's thread queue (or, with `urgent` 1, its urgent queue) has allocated
and has drained and reused. The queue allocates a segment only when it has none to
reuse, so `allocated` stays at what the largest backlog needed; `tests/thread_queue_growth`
checks that it does not grow over repeated bursts.

### Ordering a notification behind a one-sided put

A put issued with `CmiIssueRput` completes locally once its bytes are in the
destination buffer, so a notification sent from its acknowledgement -- "your
buffer is filled" -- arrives after the data, through the pool or the network.
The acknowledgement of `CmiIssueRputSignal` says only that the source buffer
may be reused; its signal is what says the data has landed. A notification
sent from that acknowledgement goes through the pool when the destination is a
peer process on this host, and the pool does not wait for the network, so the
notification can overtake the data it is announcing.

The Converse zerocopy Direct API keeps a put's acknowledgement on the backend
(`CommRputLocalHandler`), and a persistent channel to a pool peer sends the
payload inline rather than putting at all (`writeToBuffer`). A layer that
sends a notification before its put is known to have landed can keep the
notification off the pool with these:

```c
void CmiIpcBeginNetworkOnly(void); /* sends from this PE stay on the backend */
void CmiIpcEndNetworkOnly(void);   /* ...until here; nestable */
bool CmiIpcReaches(int destNode);  /* would the pool carry a message there? */
```

`tests/rdma_ipc_ack` covers the Direct API case from both sides: that the
acknowledgement is kept off the pool, and that the destination's buffer really
holds the data by the time the acknowledgement is delivered.

### Caveats

* `+ipc` makes Reconverse call `CmiInitCPUTopology` during startup, because
  the pool has to know which processes share a host. That adds a small
  collective to startup and prints the usual topology line.
* Cross-partition sends (`CmiInterSyncSend` and friends) always use the
  communication backend.
* Messages from one PE to another that both go through the pool arrive in the
  order sent, with any number of PEs per process: each PE has its own receive
  queue and is the only one that takes from it (`tests/ipc_order` checks
  this). But a message under the cutoff and one over it travel by different
  routes, so they can cross, and so can a message sent while the destination's
  pool is full and one sent after. Converse has never ordered messages
  between PEs, so none of this breaks a guarantee, but a program that happened
  to rely on the ordering the network backend gave it will notice. A one-sided
  put is reordered against pool messages the same way, and there it *can*
  break a program: see [Ordering a notification behind a one-sided
  put](#ordering-a-notification-behind-a-one-sided-put).
* When a host runs more than one process, each may have at most 512 PEs and
  the host at most 1,024 (`kMaxIpcRanks`, `kMaxIpcHostPes`); a larger run
  stops at start-up with an error. `++ipccutoff` is at most 1 MiB.
* A process killed outright (not `CmiExit`) leaves its POSIX shared memory
  segment behind in `/dev/shm`; a clean exit unlinks it. `xpmem` has nothing
  to leave behind.

## Regions and counters (`conv-region.h`)

An owner PE registers a buffer once as a region, divided into pieces if it
likes, and creates a counter: a count of the contributions it expects in a
round and an action to run when they have all arrived. It sends each origin a
target, a plain 256-byte value naming one piece and one counter. The origin
attaches to the target once (`CmiAttachTarget`) and then, every round,
`CmiPut` copies its data into the piece and decrements the counter; the
contribution that completes the round queues the action on the owner PE,
which re-arms the counter (`CmiCounterRearm`) once it has finished with the
data. `CmiSignal` is a contribution with no data, `CmiGet` reads a piece, and
`CmiPut` can decrement a counter of the origin's own when its source may be
reused.

Implemented so far: contiguous host memory, with origins on the owner's PE, on
other PEs of its process, and in other processes. With `+ipc`, a process on
the owner's host decrements the owner's counters through a shared counter
area and copies straight into regions from `CmiRegionAlloc`, which then come
from a shared region arena (`+region_arena_bytes`); in `+ipcmode xpmem` it
copies into regions of user memory (`CmiRegionCreate`) too, through xpmem
attachments. Everything else, including user memory in shm mode, goes
through the network (a put with signal, or a message where the network has
none). The header documents each call; the implementation is described in
[doc/internals/persistent-family.md](doc/internals/persistent-family.md), and
the design in charm's `doc/persistent-family-design.md`.

Device memory works within the owner's process, from the other processes
of its host with `+ipc`, and from any other process through the network. A
region of kind
`CMI_MEM_DEVICE` (from `CmiRegionCreate` on device memory, or
`CmiRegionAlloc`) needs a table of device operations installed with
`CmiRegionSetDeviceOps`: Charm++ installs one built on HAPI, a Converse
program in a CUDA or HIP build can install `CmiDeviceOpsNative()`, and tests
without a GPU use `CmiDeviceOpsMock()`, in which device memory is host memory
and a copy completes one scheduler iteration after it is issued. A `CmiPut`
or `CmiGet` into or from a device region, or with a stream, issues its copy
on that stream (NULL: the default stream) before it returns, and decrements
its counters once the copy has completed; a PE's completions are batched per
stream and device, and recorded when either changes, at 256 copies, and at
the end of each scheduler iteration. A batch's completion is recorded after
whatever the handler queued on the stream after its puts, so it also waits
for that work: for the decrement to come when the copies land while a kernel
runs, put on a stream of your own (ordered after the producer with an event),
not on the kernel's stream. Do not destroy such a stream before the PE's next
scheduler iteration. Managed memory is refused for regions of either
kind. A process on the owner's host, with `+ipc` in both, copies into and
out of a device region through a CUDA or HIP IPC mapping of the owner's
allocation, opened at its first attachment and closed when its detach notice
is sent; the owner's device must be visible to it, so launch with every GPU
of the node visible to each process (check `CUDA_VISIBLE_DEVICES` or
`ROCR_VISIBLE_DEVICES` in each task: Slurm's GPU binding can hide them).
Every other device put or get to another process goes through the network:
a put with signal or a one-sided get, issued from the calling PE's scheduler
once the work queued on its stream has completed. A process of the owner's
host that cannot use the IPC mapping says once why it uses the network. A
counter whose round received such a write into device memory flushes the
device's GPUDirect writes before its action runs (where the GPU does not
order them itself); a counter with no action is flushed when its owner PE's
`CmiCounterValue` finds the round complete; `CmiCounterLanded` flushes the
writes its count includes, `CmiRegionLandedUncounted` those of the puts
without a counter its count includes, and `CmiCounterMove` and the destroy
of a device region flush as well. Device work sees such a write only after
one of these on the owner PE; a `CmiSignal` from another process writes no
device memory and sets no device for a firing to flush. Work queued on the stream after
such a put or get runs before the transfer: do not change a put's source
before its `local` fires, and do not read a get's destination before then.
In a run of several processes where the network has one-sided transfers and
put with signal, every device region is registered with the network when it
is created, whichever path its transfers take; `+nordma` avoids it, and so
does a network without put with signal (`+lci_no_put_signal`), where device
transfers are staged and no registration is used. Where the network has no
one-sided transfers (`+nordma`, the LCW backend), or no put with signal,
device puts and gets to another process without the
IPC path are staged through host memory: the origin copies a put's source
into pinned memory on its stream and sends the put message, and the owner
copies it into the region on a stream of its own and decrements the
counter once that copy has completed; a get is the get request, a copy out
of the region at the owner and the reply, copied into device memory at the
reader. Every device operations table must have `allocPinned`,
`freePinned` and `runtimeStream` (`CmiRegionSetDeviceOps` aborts without
them; the native and mock tables have them). The process's PEs share one
pool of pinned buffers, kept for reuse up to 64 MiB of unused ones. A
process that stages says so once. For a host region with a stream, where
the device operations lack `allocationBase` or `allocationId` and the
transfer would take the network, and for device memory whose allocation
they cannot find (one notice), a device put or get to another process
without the IPC path returns `CMI_REGION_EUNSUPPORTED`.

**Device memory must be registrable with the NIC.** In a run of several
processes where the network has one-sided transfers and put with signal,
the memory of every device region, the device source of a put and the
device destination of a get to another process are registered with the
NIC, which needs GPUDirect RDMA (the peermem kernel module, or DMA-BUF).
Where the NIC refuses a registration (for example, on a node without the
peermem module when DMA-BUF cannot be used), the transfers
are staged as above instead: a region refused at `CmiRegionCreate` is
reached by every other process through messages (host memory) or staging
(device memory), and a device source or get destination refused at a
transfer stages that transfer and later ones from or into its allocation.
Each prints one notice per process (every refusal under `+region_verbose`).
A transfer that has no path through host memory aborts instead, naming the
buffer and the remedy, `+nordma`: a zero-copy buffer
(`CmiSetRdmaBufferInfo`, used by Charm++'s zero-copy API and
`CkDeviceChannel`) whose registration is refused. `+nordma`, which also
turns off one-sided transfers for host regions, or `+lci_no_put_signal`
avoids registering device memory: device puts and gets to another process
without the IPC path are then staged from the start. The fallback needs
LCI to throw on a refused registration, as it does by default: with
`LCT_ABORT_ON_ASSERT=1` in the environment LCI aborts at the refusal.

One failed registration can make later ones fail. LCI's ibv backend stops
using DMA-BUF in a process at its first DMA-BUF registration that fails, and
prints "DMA-BUF registration failed. Fall back to ibv_reg_mr". On a node
without the peermem module, every device memory registration the process
makes after that is refused, also of buffers the NIC could register: device
puts and gets that need one are staged, and a zero-copy device buffer
aborts.

Each process with `+ipc` and a host peer creates up to two POSIX shared
memory objects, `/cmi<pid>n<node>c` (its counters) and `/cmi<pid>n<node>r`
(its region arena), named by its pid and its process number, and removes
them at exit. A run that aborts or is killed leaves them behind, as it
leaves the IPC pool's segments; on Linux they are in `/dev/shm`, and a later
process with the same pid and process number replaces them.

**A round protocol.** The owner, on its PE:

```c
static CmiRegion reg;
static CmiCounter ctr;
static int nOrigins, step, lastStep;

static void onRound(void *mem, CmiCounter c) {
  consume(mem);                     /* the last read of this round's data */
  if (++step == lastStep) {         /* every origin detaches after its last put */
    CmiRegionDestroy(reg, 0, NULL, NULL);  /* frees mem once complete */
    CmiCounterDestroy(ctr, 0, NULL, NULL);
    return;
  }
  CmiCounterRearm(c, nOrigins);     /* after the last read, and before */
  startNextStep();                  /* anything that lets an origin put again */
}

void ownerSetup(size_t bytes) {
  void *mem = CmiRegionAlloc(nOrigins * bytes, CMI_MEM_HOST, 0, 0, &reg);
  ctr = CmiCounterCreate(nOrigins, CmiCounterActionFn(onRound, mem), 0);
  for (int o = 0; o < nOrigins; o++) {
    int piece = CmiRegionAddPiece(reg, o * bytes, bytes, NULL, 0);
    CmiTarget t = CmiTargetMake(reg, piece, ctr);
    sendTarget(o, &t);              /* copy it into any message */
  }
}
```

An origin, on any PE, once its target has arrived:

```c
CmiAttachment a = CmiAttachTarget(&t);
/* srcFree: a counter of this PE, e.g. N = 1 with CMI_COUNTER_AUTO_REARM,
   whose action runs once src may be overwritten */
for (each step) {
  wait until the program's logic says the owner has finished with the
  previous step's data;
  if (CmiPut(a, 0, src, bytes, NULL, srcFree, NULL) != CMI_REGION_OK)
    CmiAbort("CmiPut failed\n");
}
CmiDetachTarget(a, NULL, NULL);     /* after the last put */
```

Rules that the example follows:

- **Readiness is the application's.** A put lands when it arrives, whatever
  the owner is doing. An origin puts round r+1 only when the program's logic
  says the owner has finished with round r's data: a reduction between
  steps that the owner joins after its last read, two buffers by parity, or
  a credit counter the owner signals (design 4.9).
- **Re-arm after the last read**, in the action or later, and before the
  owner sends anything that lets an origin put the next round. A
  contribution that arrives before the re-arm is counted correctly, but an
  error-checking build aborts on it. `CMI_COUNTER_AUTO_REARM` re-arms just
  before the action runs; use it only when the action is the last use of
  the data and no origin can put the next round before the action has run,
  since nothing checks it.
- **Source reuse.** With a local counter, `src` may be overwritten once it
  fires. Without one, `src` is free when `CmiPut` returns only within the
  owner's process, from a host peer through shared memory, and for a put
  that travels as a message; a put with signal reads it until its local
  completion.
- **Teardown.** Origins detach after their last put; transfers still in
  flight are allowed, and the detach waits for them. The owner destroys
  once the action of a round that every origin's puts counted toward has
  started, not merely once the round has fired: an action that has not
  started when a region is destroyed would read it later. A counter whose
  destroy has been called runs no further action. For puts without a
  counter, or a counter destroyed before its last round fired, each
  origin detaches with a done callback,
  `CmiDetachTarget(a, done, arg)`, and sends the owner its message from
  `done`; the owner destroys once it has every origin's message. `done` runs
  once the owner has applied the origin's detach notice, so the destroy then
  waits for every put the origin reported. A message sent right after
  `CmiDetachTarget(a, NULL, NULL)` is not enough in those two cases:
  messages are not ordered, so it can arrive before the origin's
  registration and notice, and the destroy then completes without waiting
  for that origin's puts. A get reads the region until it completes, so the
  owner destroys only after every origin's gets have completed, not just
  been issued. A counter given as `local` must outlive the transfers that
  decrement it.
- **Check the result** of `CmiPut`, `CmiGet` and `CmiSignal` (they are
  declared warn-unused-result): an error code means nothing was transferred
  or counted.
- **Puts without a counter** tell no one that they have landed. During the
  run, from another process, only quiescence detection (Charm++) shows it;
  a message from the origin can arrive before the data, and a put's local
  completion means only that `src` may be reused. At teardown the origins
  detach with a done callback and send their message from it, and the
  region's destroy, called once the owner has every origin's message, waits
  for every such put (above). When the owner must know during the run, give
  the target a counter (one with no action costs the same, and
  `CmiCounterValue` shows the count).
- **An attachment may be shared** by the PEs of its process, and used by
  several of them at once.

**For a runtime that carries contributions itself** (Charm++'s migration of
region and counter owners, design 10.3): `CmiCounterContribute(c, k)` makes
a contribution of weight k on the owner PE, counted, fired and reported to
quiescence detection as k contributions within the owner's process would
be. `CmiCounterLanded(c)` returns how many contributions have reached a
counter, and `CmiRegionLandedUncounted(r)` how many puts without a counter
from other processes have landed in a region, so that a runtime that knows
how many its origins made can tell when they have all landed.
`CmiCounterMove(c, &state)` ends a counter and writes its state (the round
in progress, early contributions, the round numbers), and
`CmiCounterCreateFrom(&state, action, flags)` continues it on another PE,
in any process of the program, with a new index; `CmiCounterActionPending(c)`
says whether a fired round's action has yet to start, which
`CmiCounterMove` refuses. `CmiAttachmentInFlight(a)` counts the transfers through one
attachment that have been issued and have not completed locally (puts with
signal and gets from another process), so that a runtime can wait for an
object's own transfers before it migrates the object.

Every build aborts on a put, get or signal through a detached attachment or
one whose owner ended it, on a put or get through a target whose region or
counter was destroyed (within the owner's process, or from a host peer
through shared memory), and on a re-arm before the round's action has
started. To another process the refusal is exact, through the network or
shared memory: a transfer through an attachment the owner ended either
aborts or is waited for. Within the owner's process it is a check made
before the copy, which a destroy that completes during the call can miss,
so origins there stop before the owner destroys, `CMI_DESTROY_DETACH_ALL` or
not; a host peer's check of the region or counter before its copy through
shared memory can miss such a destroy the same way. The CMake option
**`RECONVERSE_ERROR_CHECKING`** (`AUTO`, the default, is on in builds where
`CMK_OPTIMIZE` is 0, decided again at every configure; `ON` or `OFF` overrides
it) adds the checks that cost something on every contribution: a contribution
that arrives after its round fired and before the re-arm, and, for counters
created with `CMI_COUNTER_CHECK_ROUNDS`, one that would count in place of
another round's. The same option turns on the checks for duplicate frees of
messages (see `+msg_free_history`).

## Randomized message order (`+randomized_msgq`)

A debugging mode. With `+randomized_msgq`, each PE's scheduler loop moves
every message in its own sources into one pool before running anything:
the converse thread queue, the PE priority queue (self-sends included),
messages the network just delivered and blocks a peer process left in the
shared-memory IPC pool. From the sources it shares with the other PEs (the
node queue, the node priority queue and the task queue with
`CMK_TASKQUEUE`) it takes one message per iteration, so the rest stay where
the other PEs can run or steal them at the same time, as under the default
loop. It then runs one message chosen uniformly at random from the pool,
and repeats. Nothing bypasses the pool, so priorities, FIFO order and
Charm++'s `[expedited]` entries are not respected, and a program that
depends on message order without guaranteeing it tends to fail quickly.

```
$ ./reconverse_megarecon +pe 4 +randomized_msgq
Reconverse> Randomized message queue (+randomized_msgq, seed 1791586969496906): priorities, FIFO order and [expedited] are not respected.
```

Each PE seeds its own `std::mt19937_64` from the base seed and its PE
number, and reduces its output to a pool index itself, so a seed gives the
same draws with every compiler and standard library. Passing
`+randomized_seed <N>` repeats the sequence of draws; it does not make the
run deterministic, because message arrival timing still varies. Without
`+randomized_seed`, each process takes its own seed from its clock and the
banner shows process 0's, so pass the flag to repeat a multi-process run.

Charm++ under this mode (branch `recharm`, 2026-10-10): megatest
passes except its `priotest` module, which checks priority order; the
Charm++ CI test set and `sdag`, `load_balancing`, `reductionTesting`,
`chkpt` and `demand_creation` pass; `tests/charm++/delegation/multicast`
hangs on more than one PE, an ordering dependence in CkMulticast's
migration path that the mode found (charm #4032).

The mode is a separate scheduler loop chosen once when `CsdScheduler()` or
`CsdSchedulePoll()` is entered; the default loop is unchanged and costs
nothing extra when the flag is absent.

Together with `+thread_queue_per_producer`, the loop gets slow at many PEs
per process: each take from the thread queue walks every producer that has
pushed to it (#271), so at 64 PEs per process a backlog of N messages costs
on the order of N µs per iteration. The default thread queue takes each
message at the same cost with any number of producers.

## Aborts and stack traces

`CmiAbort` prints its reason and the calling thread's stack (demangled) to
stderr, asks the process manager to end the other ranks, and aborts. The
process-manager step goes through LCI's `LCT_pmi_abort`: under `srun` with
`--mpi=pmi2` or `--mpi=pmix`, and under `mpirun`, the whole job ends at once;
`lcrun` ends the other processes itself when one exits with a failure; with
the file PMI backend (no launcher) nothing else is needed.

In a job that other processes have joined (`+coordinator`), an abort or a crash
of any process ends the processes of the other launches too, through
`charm_coordinator` (doc/internals/rescale.md, "When a process ends early").
In those, flush functions (`CmiRegisterAbortFlush`, below) run on a thread that
is no PE, where `CmiMyPe()` is 0, and the abort hook does not run.

`CmiSetExitHook(fn)` registers a function that `ConverseExit` calls once per
process with the exit code, on the thread of rank 0 (the thread that called
`ConverseInit`), after every PE of the process has stopped and the node is
torn down, immediately before `exit`. An MPI program that starts Converse
from `main` uses it to call `MPI_Finalize` on the thread that initialized MPI.

A program that owns the job can end it its own way: `CmiSetAbortHook(fn)`
registers a function that `CmiAbort` calls once per process, with code 1 and
the formatted reason, after printing and before the process-manager step.
If the hook returns, `CmiAbort` goes on as usual. A hook that ends the
process itself should call `_Exit(code)` or `MPI_Abort`: an `exit()` from the
hook, or from anything else during the abort, ends in `abort()`, because
`exit()` would run the static destructors while the other PEs run. Another PE
that aborts
meanwhile waits for the hook, so that its `abort()` does not end the process
before the hook has ended the job, but for at most 10 s; the hook must not
take Converse locks, which an aborting PE may hold. Reconverse registers no
hook itself. MPI interop needs one, because there LCI bootstraps over LCT's
tcp backend, whose abort reaches no other process: Charm++'s `CharmLibInit`
registers a hook that calls `MPI_Abort` (charmplusplus/charm#4254).

`abort()` skips the process's exit handlers, and with them the clang profile
runtime's write of a coverage profile. `CmiRegisterAbortFlush(fn)` registers
an `int fn(void)` that `CmiAbort` calls before the hook; up to 8, run once per
process in the order registered, with other aborting PEs waiting for them as
for the hook. With `-DRECONVERSE_COVERAGE=ON` (set by Charm++'s `--coverage`)
`CmiAbort` first writes reconverse's own profile. Each image linked with the
profile runtime (libreconverse, the executable) has its own copy of it, so an
executable that is instrumented registers its own `__llvm_profile_write_file`;
Charm++ does this in coverage builds.

Fatal signals
(SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT) print the PE, the signal and a
stack trace, then re-raise with the default disposition, so exit status and
core dumps are unchanged. A C++ exception that nothing catches ends the run
through `CmiAbort` ("uncaught C++ exception: <its text>"), so the launcher
ends every process. `+truecrash` leaves those handlers uninstalled for
a debugger or a core dump that should see the fault first-hand. On Linux the
executable's own functions appear in the traces only when it is linked with
`-rdynamic` (reconverse's CMake interface adds it to its consumers; Charm++'s
charmc does for reconverse targets).

## CCS (Converse Client-Server)

CCS lets a program outside the parallel job send requests to handlers
registered inside it and read their replies over a TCP socket; Charm++'s
liveViz, PythonCCS and the CCS builtins use it. It is part of
libreconverse: `conv-ccs.h` for the server side (`CcsRegisterHandler`,
`CcsSendReply`, `CcsDelayReply`, `CcsSetMergeFn`), `ccs-client.h` plus the
`ccs-client` static library for the client side, which needs no Converse.
`ConverseInit` initializes CCS on every PE; a program registers its
handlers in its start function and never calls `CcsInit`.

Nothing listens unless the run is started with `++server` (an OS-chosen
port), `++server-port <port>` or `++server-auth <file>`. PE 0 then opens
the socket and prints `ccs: Server IP = ..., Server port = ...`, polls it
from the `CcdPERIODIC` condition, forwards each request to its PE as a
Converse message, and sends every reply. A request addressed to PE -1 is a
broadcast: every PE's reply is combined by the handler's merge function
(`CcsSetMergeFn`; `CcsMerge_concat` and the sum/max/min families are
provided) in a `CmiReduce`. A request with a PE list is a multicast,
combined the same way with `CmiListReduce` over that list, under the
reduction id `CcsSetMergeFn` took from `CmiGetGlobalReduction`.
`tests/ccs` runs all three through the client library.

Not carried over from classic Converse: CharmDebug's conditional delivery
and stdio forwarding, which depend on the Converse debugger.

There is no charmrun to relay requests, so the client must reach PE 0's
socket on its compute node. On a cluster whose compute nodes are reachable
from the login node but not from outside, forward the port through the
login node with ssh and point the client at localhost:

```
# job script: a fixed port, so the address is known
srun --mpi=pmix -n 2 ./app +pe 4 ++server ++server-port 1234
# job output: ccs: Server IP = <address>, Server port = 1234
# laptop:
ssh -L 1234:<compute node>:1234 <login node>
./client localhost 1234
```

Verified on NCSA Delta (2026-10-20): examples/converse/ccstest from Charm++
run under srun on a cpu-interactive node, client on a laptop through
`ssh -L`, replies from all four PEs. `++server-auth <file>` protects the
socket as before.

## No-restart rescale (`RECONVERSE_SHRINK_EXPAND`)

Built with `-DRECONVERSE_SHRINK_EXPAND=ON`, a program can rescale its job
while it runs, without restarting its processes. Every PE leaves the
scheduler at a moment called the rescale point, and every process then runs
initialization a second time (the survivor pass). This is the Converse part
of Charm++'s no-restart shrink/expand. A rescale keeps every process (the
no-op), removes some, adds some, or both; removing and adding processes is
experimental. How the rescale point works inside is described in
[doc/internals/rescale.md](doc/internals/rescale.md).

### Starting and rescaling

Start the program with `ConverseInitRescalable(argc, argv, fn)` instead of
`ConverseInit`, with one PE per process. A run with more PEs per process is
refused at startup with exit status 1.

To rescale:

1. Every process calls `CmiRescaleRequest(NULL, CmiNumNodes(), CmiNumNodes())`
   for the no-op, or `CmiRescaleRequest(stays, CmiNumNodes(), n)` to remove
   processes (see [Removing processes](#removing-processes)), with the same
   arguments everywhere, and then `CmiSetRescalePending(1)`.
2. Every PE calls `ConverseCleanup()` from a handler on its main thread, not
   from a user-level thread or a Ccd callback (`CcdCallOnCondition`,
   `CcdCallFnAfter`, a periodic one), and only after the current pass's start
   function has returned, not from a handler that `CsdSchedulePoll` or
   `CsdScheduler` runs inside it. Each of these aborts the run. This call is
   a rescale point.

When the rescale is carried out, `ConverseCleanup` does not return: it jumps
(`longjmp`) back to `ConverseInitRescalable`. The handler that calls it must
therefore free the message it is running, or hand it on (send or enqueue
it), before the call. C++ objects in the stack frames the jump skips, from
the handler up to `ConverseInitRescalable`, are not destroyed: their
destructors do not run, so the handler must not hold, for example, a
`std::vector` or a lock guard on its stack across the call.

`ConverseCleanup` then does four things:

1. It waits until every Converse message sent from one process to another
   has arrived. Messages that arrive now are queued, not run. If the job is
   not quiet 120 s after every process has reached the rescale point, the
   run aborts and prints the message counts. Only PE threads may send
   messages in a rescalable run.
2. It checks that no Converse reduction (`CmiReduce`, `CmiNodeReduce`) is in
   progress on any process. If one is, the rescale is **postponed**:
   `ConverseCleanup` returns `CMI_RESCALE_POSTPONED` on every PE, and the
   request stays pending. PE 0 prints, once per request,
   `Reconverse> Warning: rescale N postponed: a reduction is in progress
   (...); it will be retried at the next rescale point`. A program lets its
   reductions complete (waits for their results) before its rescale point,
   or calls `ConverseCleanup` again at a later point.
3. It checks the layer above's check, if one is set (see below). If it
   fails, the rescale is postponed in the same way, and the warning names
   the entry. If processes are to leave, a message in any scheduler queue
   of the job postpones the rescale too.
4. It does not return. Every process that stays jumps back into
   `ConverseInitRescalable`, which calls the hook set with
   `CmiSetRescaleResumeHook` and then `ConverseInit` again. PE 0 prints
   `Reconverse> Rescale N: the job was quiet after ...` and
   `Reconverse> Rescale N: continuing with ...`.

### Removing processes

```c
void CmiRescaleRequest(const char *availVector, int numOldNodes,
                       int targetNumNodes);
const char *CmiRescaleMembershipRefusal(void);
const char *CmiRescaleJoinRefusal(void);
int CmiRescaleMembershipChanged(void);
int CmiRescaleNewNode(int oldNode);
```

`availVector` has one byte per process, nonzero for a process that stays
(`NULL`: all do), and `targetNumNodes` is the number that stay. Process 0
must stay. The processes that stay keep their order and are numbered from 0
without gaps: when 1 of 4 leaves, 2 becomes 1 and 3 becomes 2. After the rescale,
`CmiRescaleNewNode(old)` gives the new number of the process that was `old`
(-1 if it left), and `CmiRescaleMembershipChanged()` is nonzero if the last
rescale removed or added processes.

A process that leaves loses its Converse state and everything the program
kept in it. `ConverseInitRescalable` returns in it, usually to `main`, which
ends the process; the exit hook (`CmiSetExitHook`) is not called there. The
process has left the job and must not call Converse again. In the others
the PE and process numbers can change, so a program that keeps such numbers
translates them with `CmiRescaleNewNode`.

A message in a scheduler queue postpones a rescale that removes or adds processes,
so the program reaches the rescale point when every message has been
handled.

Processes can also be added. Start `charm_coordinator --port P`
(it is built with Reconverse), the job with
`+coordinator <host>:P`, and later, on any host that can reach both, the same
program with the same `+coordinator`, `+pe 1` and `+newcomer`. Its start function gets
the job's arguments, which the coordinator has; only `+pe`, `+p`, `+ppn` and `+pemap`
are taken from its own command line. A program that reads its
arguments before `ConverseInitRescalable` sees its own. The coordinator serves
one job and keeps running after it ends, so the script that started it must stop
it then, and not earlier: without it, an abort ends only the processes started
with the one that aborts. The coordinator and
all processes need the same `CHARM_COORDINATOR_TOKEN` in their environment. `CmiRescaleWaiting()` on
process 0 returns how many wait, and a target of the number that stay plus
`k` takes in `k` of them; they get the last numbers. In a process that is
to join, the start function runs once before that, with
`CmiRescaleJoining()` nonzero: it registers its handlers and starts nothing,
and it runs again when the process has joined. `CmiRescaleKeptNodes()` is
the number of processes that were in the job before. A process that joins
applies `+pemap` when it has its PE number. The others keep their CPUs, so
that CPU can be one that another process holds. With `+setcpuaffinity` alone it
runs unbound. It ignores `++server` and
`++server-port`: process 0 has the CCS server.

`CmiRescaleMembershipRefusal()` returns `NULL` when the run can remove
processes, and otherwise the reason: one of `CmiRescaleRefusal()` (below), a
run of one process, or a communication backend that cannot change the set of
processes. It needs LCI with its libfabric (OFI) backend, which
`LCI_ATTR_BACKEND=ofi` selects where LCI's default is another one, and an LCI
that has `reconfigure_peers`. `CmiRescaleRequest` aborts with this reason, when
process 0 is to leave, and when the target is below the number that stay.
`CmiRescaleJoinRefusal()` is the same for a request that adds processes. Its
further reasons are a job without `+coordinator`, and a handler registered after
the first pass's start function: a process that joins runs the start function
only and would give the next handler that number. While
fewer processes wait to join than the target needs, the rescale point is
postponed.

### A check of the layer above

A layer above Converse can have the rescale point postponed for its own
state with

```c
typedef void (*CmiRescalePointCheckFn)(long *values);
void CmiRescaleSetPointCheck(int n, const int *kinds,
                             const char *const *names,
                             CmiRescalePointCheckFn fn);
```

Each of the `n` entries is `CMI_RESCALE_POINT_OPEN`, one long that must sum
to zero over the job (something still open), or `CMI_RESCALE_POINT_PAIR`,
two longs, "sent" then "done", whose sums over the job must be equal. In
each flush round of the rescale point, `fn` fills the longs in the order of
the entries, at most `CMI_RESCALE_POINT_MAX` (16). They are summed in the
same allreduce as Converse's own counts. If, once the messages are quiet,
an OPEN sum is not zero or a PAIR's sums differ, `ConverseCleanup` returns
`CMI_RESCALE_POSTPONED` on every PE, and PE 0 prints
`Reconverse> Warning: rescale N postponed: <name>: ...`. `fn` must not send
or call the scheduler. Every process registers the same entries, before its
first rescale point; the names are copied. A `NULL` `fn` removes the check.

### Exit and rescale

One PE orders exit and rescale for the whole job. It does not arm a rescale
after it has started the exit. When an exit request reaches it after it has
armed a rescale, it holds the exit until the survivor pass has run the start
function, or first withdraws the rescale with `CmiSetRescalePending(0)`.

The run aborts when:

- an exit message (`CmiExit`) or `ConverseExit` reaches a process on which a
  rescale is pending;
- a rescale is armed, or the rescale point reached, on a process on which
  the exit has started;
- some processes reach the rescale point while others exit. The message is
  `k of N processes reached the rescale point while the others exited`.

### The survivor pass

The survivor pass does not repeat Converse's initialization. The process
keeps the communication backend, the runtime options, the queues and the
messages in them, the handler table, the reduction tables and counters,
`Cpv` variables (`CpvInitialize` keeps a cell the thread already has), Ccd
callbacks, the CCS table and server, the message pool, the user-level thread
state and the timer epoch (`CmiWallTimer` does not go backwards). After a
no-op rescale it also keeps the CPU topology and the CPU binding. The
initialization hooks of the layer above (isomalloc, tracing) are not called
again.

The survivor pass calls the start function again, with the arguments of the
first pass. `CmiRescalePass()` returns 0 on the first pass, 1 after the first
rescale, 2 after the second, and so on. Messages queued at the rescale
point, and Ccd callbacks that are due, can run inside the start function
wherever it polls the scheduler (for example `CsdSchedulePoll`), before it
returns. A layer that cannot take them yet points its handlers at a buffer
in the resume hook.

Code above Converse must:

- repeat its handler registrations on the survivor pass, in the order of the
  first pass, up to the end of the start function, or keep them. Each
  registration gets the index it got on the first pass. A different function
  at an index, or fewer registrations by the end of the start function,
  aborts the run. Later registrations are appended as usual, but no process
  can join after one;
- call `CmiNumberHandler` only on an index that `CmiRegisterHandler`
  returned;
- not register Ccd callbacks again (they are kept);
- not reach the rescale point while the topology gather of
  `CmiInitCPUTopology`, a one-sided transfer, or a send on a persistent
  channel (`CmiUsePersistentHandle`) is in progress. The rescale point does
  not detect these, and when processes leave the data can be lost.
  `CmiPersistentHandleCount()` (`persistent.h`) returns
  the number of persistent channel ends on the calling PE: its send ends, and
  the receive ends whose buffers it holds (a channel from
  `CmiCreatePersistent` to a PE of the same node has none). Every live
  channel counts on at least one PE, so a layer above can refuse a rescale
  while the counts summed over all PEs are above 0.

A survivor's start function may keep registrations instead of repeating
them:

```c
void CmiRescaleKeepHandlers(int n);
int CmiRescaleStartupHandlerCount(void);
```

`CmiRescaleKeepHandlers(n)` keeps the next `n` registrations of the first
pass's start function (all that remain for `n < 0`) with their indices and
their current table entries. Call it on each PE, on a survivor pass, inside
the start function; elsewhere, or with `n` larger than what remains, it
aborts. Registrations after it continue the replay, so a start function can
keep some, repeat others (such as those of `CmiInitCPUTopology`) and keep
the rest. `CmiRescaleStartupHandlerCount()` returns, inside the start
function, the handlers it has registered or kept so far on this pass, and
after it, the number the first pass's start function registered; record it
on the first pass at each point where a survivor will switch between keeping
and repeating.

### Runs that cannot rescale

A rescalable run refuses, at startup, the options it cannot rescale with:
`+ipc` (or `+ipcmode` other than `off` or `none`), `+randomized_msgq`,
`+partitions` (or `+replicas`), and the LCW backend in a job of more than
one process. Every process exits with status 1, and process 0 prints the
reason, naming the option given, to stderr, for example

```
Error: a rescalable run (+rescalable, ConverseInitRescalable) cannot be combined with +randomized_msgq: drop one of the two options
```

These are refused in `ConverseInit`, before any PE thread starts. A build
with `CMK_USE_SHMEM` (which Charm++'s `--enable-shmem` sets; Charm++ then
builds a shared-memory pool in its start function) is refused there too,
so in such a build a rescalable program that uses Reconverse alone is
refused as well.

```c
const char *CmiRescaleRefusal(void);
```

returns `NULL` when the run can reach a rescale point, and otherwise the
reason: one of the texts above, `this run was not started with
ConverseInitRescalable`, or, in a build without the option, `reconverse was
built without RECONVERSE_SHRINK_EXPAND`. `CmiSetRescalePending(1)` aborts
with the same reason when it is not `NULL`.

`tests/rescale_noop` runs a counted ring through several no-op rescales,
with and without a reduction open at the rescale point, with a check of the
layer above that postpones each rescale twice (`-pointcheck`), with
survivors that keep their registrations (`-keep`), and checks the refusals
and `CmiRescaleRefusal()`. `tests/rescale_shrink` removes the last process,
an interior one, two at once, and one at a time until one is left.

## Example Steps to Build and Run Reconverse

### Build and run Reconverse on your own laptop with autofetched LCI backend

#### Prerequisite:
- `libfabric` as LCI's network backend for shared memory system.
You can install them with
```
$ sudo apt install libfabric-bin libfabric-dev
```

#### Build reconverse
```
$ git clone https://github.com/charmplusplus/reconverse.git
$ cd reconverse
$ mkdir build
$ cd build
$ cmake ..
$ make
```
The pinned LCI is fetched and built by default (see "Which LCI is used").

#### Run reconverse
Using `lcrun` to run the reconverse example is typically the most simplest way. First, you need to locate LCI's `lcrun` executable. It is located in the LCI source directory and will be installed to the `bin` folder if you installed LCI by yourself. If you used the cmake autofetch support, it will typically be located in the `<build_directory>/_deps/lci-src` folder.

Run the reconverse example with `lcrun`:

```
$ cd build/
$ _deps/lci-src/lcrun -n 2 test/ping_ack/reconverse_ping_ack +pe 4
```

**Note:** if you installed `libfabric` in a non-standard location, the linker *may* complain it cannot find the libfabric shared library, in which case you need to let the linker find them by
```
export LD_LIBRARY_PATH=<path_to_libfabric_lib>:${LD_LIBRARY_PATH}
```

### Build and run Reconverse on NCSA Delta with autofetched LCI backend

To use CMake Autofetch support:
```
$ git clone https://github.com/charmplusplus/reconverse.git
$ cd reconverse
$ mkdir build
$ cd build
$ cmake -DLCI_NETWORK_BACKENDS=ofi ..
$ make
```
Note: Explicitly specifying `-DLCI_NETWORK_BACKENDS=ofi` is only needed for Slingshot-11 systems.

Run the reconverse example with `srun`:

```
$ cd build/
$ srun --mpi=pmi2 -n 2 test/ping_ack/reconverse_ping_ack +pe 4
```

### Build and run Reconverse on NCSA Delta with your own LCI installation

If you want to install LCI by yourself, here is an example build procedure on NCSA's Delta machine using the OFI layer:

```
$ git clone https://github.com/uiuc-hpc/lci.git --branch=lci2
$ cd lci
$ export OFI_ROOT=/opt/cray/libfabric/1.15.2.0
$ export LCI_ROOT=/where/you/want/to/install/lci
$ cmake -DCMAKE_INSTALL_PREFIX=$LCI_ROOT .
$ make install
$ cd ..
$ git clone https://github.com/charmplusplus/reconverse.git
$ cd reconverse
$ mkdir build && cd build
$ cmake ..
$ make
```

`LCI_ROOT`, exported above, is what makes the build use this LCI; without it
the pinned LCI is fetched. Unless the installed LCI is the pinned commit,
configuring warns that the combination is untested.

Run the reconverse example with `srun`:

```
$ cd build/test/pingpong
$ srun -n 2 ./reconverse_ping_ack +pe 4
```

### Build and run Reconverse with MPI

Make sure you have an MPI implementation installed (e.g., OpenMPI, MPICH, etc.). Then, to build Reconverse with the LCW backend using CMake Autofetch support:

```
$ export MPI_ROOT=/path/to/mpi  # if not installed in a standard location
$ git clone https://github.com/charmplusplus/reconverse.git
$ cd reconverse
$ mkdir build
$ cd build
$ cmake -DRECONVERSE_AUTOFETCH_LCW=ON ..
$ make
```

Run the reconverse example with `srun` or `mpirun`:

```
$ cd build/
# `+backend lcw` is optional if you only have the LCW backend
$ mpirun -n 2 test/ping_ack/reconverse_ping_ack +backend lcw +pe 4
```
