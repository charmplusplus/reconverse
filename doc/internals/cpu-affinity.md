# CPU affinity

How reconverse reads the CPUs of a host and binds PE threads to them. The code is in `src/cpuaffinity.cpp`, with the topology gather in `src/conv-topology.cpp` and the search for hwloc in `cmake_modules/FindHWLOC.cmake`. The options and the placement rules a user sees are in [`README.md`](../../README.md#cpu-affinity-setcpuaffinity-pemap).

## Finding hwloc

Affinity is built when `RECONVERSE_ENABLE_CPU_AFFINITY` is on, which it is by default when `find_package(HWLOC)` succeeds. Without it, `CmiInitCPUAffinity` still consumes `+setcpuaffinity`, `+pemap` and `+showcpuaffinity`, so the program does not see them as unknown arguments. It aborts for the first two, because a run that asks for binding must not go on unbound, and prints a notice for the third.

`FindHWLOC.cmake` also looks for the Windows names, `hwloc.lib` and `libhwloc.lib`, on every platform. Cygwin's CMake can drive MSVC but by default searches only for Unix-style names (`lib*.a`, `lib*.dll.a`), so it would not find a Windows hwloc.

## Calls

| Call | Made by | Does |
|---|---|---|
| `CmiInitHwlocTopology` | `ConverseInit`, on the main thread, before the PE threads exist | loads the topology and reads the starting binding |
| `CmiInitCPUAffinity` | the program, on every PE | handles the three options and binds |
| `CmiCheckAffinity` | the program, on every PE | the oversubscription check |

Charm++ makes both of the program's calls during its startup.

## Topology and the starting binding

Two hwloc topologies are loaded. `topology` holds what the process may use, and `legacy_topology` includes disallowed resources, for `CmiNumCores`.

`start_binding` holds the CPUs the process was started on when they are fewer than `topology` holds: a launcher bound it. `+setcpuaffinity` places the PEs within these CPUs when they are on enough cores. Processes with the same starting binding on one host divide it; they are grouped by `CmiStartBindingFingerprint`, which the topology gather carries. The placement itself is `set_auto_affinity`.

The binding is read on the main thread before any PE thread is bound. `ConverseInit` has by then undone any binding made while the network was opened.

A rescale keeps the first pass's binding; see [Topology on a no-op rescale](rescale.md#topology-on-a-no-op-rescale).

## Binding

`set_process_affinity` and `set_thread_affinity` act on the caller through `hwloc_set_cpubind`, which needs no `pid_t` or `pthread_t` and so builds on Windows too.

- `+pemap <list>`: PE k takes the k-th entry of the list, an OS index, or a logical index if the list starts with `L`.
- `+setcpuaffinity`: `CmiInitCPUAffinity` gathers the CPU topology, also if `+pemap` is given, so that the handlers it registers depend on this option alone. Without `+pemap`, `set_auto_affinity` spreads the PEs over packages, cores and hardware threads (`getPUListForAutoAffinity`).
- `+showcpuaffinity`: each PE prints where it was bound. Without the other two, PE 0 prints its mask and that affinity is not enabled.

## The oversubscription check

`CmiCheckAffinity` runs when the CPU topology has been gathered and there is more than one PE. The PEs on physical node 0 send their thread masks to PE 0, which counts the CPUs in the union. If there are fewer CPUs than PEs, it aborts, or only warns when `+setcpuaffinity` or `+pemap` was given.

The check needs a `cpu_set_t` to combine and send. The code that uses it is compiled when `CPU_OR` is defined: with glibc, and on Windows (below). On other platforms, such as macOS, the options are consumed and a notice says they are disabled.

## Strings from hwloc

`hwloc_bitmap_asprintf` and `hwloc_bitmap_list_asprintf` return memory that hwloc allocated, which must be freed by the C runtime hwloc was built against. `bitmapString` therefore uses the `snprintf` forms, which write into a buffer reconverse owns.

The published Windows builds of hwloc are MinGW DLLs that allocate from `msvcrt.dll`, while MSVC code frees from the UCRT. In a Debug build the debug heap rejects such a block with an assertion dialog, and a run with nobody to answer it hangs.

## Windows

hwloc publishes a Windows build for x64 only. An x64 `libhwloc.lib` cannot link into an ARM64 program, so CI builds with hwloc in its x64 job alone.

There is no `cpu_set_t`. `cpuaffinity.cpp` defines a mask of 1024 PUs (glibc's `CPU_SETSIZE`) with `CPU_ZERO`, `CPU_SET`, `CPU_OR` and `CPU_COUNT`, and `get_thread_affinity` fills it from hwloc.

hwloc's Windows headers include `<windows.h>`, so `cpuaffinity.cpp` includes `win32_compat.h` first for `NOMINMAX` and `WIN32_LEAN_AND_MEAN`.

### Processor groups

On a host with more than 64 logical processors, Windows splits them into processor groups of at most 64. A thread's affinity is within one group, while the topology's root covers all of them.

`CmiInitHwlocTopology` therefore asks for the binding of the process, not of the thread. The thread query would return one group, and the process would look as though a launcher had bound it, with every PE then placed in that group. For a process that spans several groups hwloc cannot answer the process query, which leaves `start_binding` unset. For a process in one group it returns that group's mask (`start /affinity`).

`get_thread_affinity` uses the thread query, so the oversubscription check sees each thread's group mask. Neither path has been run on a host with more than 64 logical processors; see [#419](https://github.com/charmplusplus/reconverse/issues/419).
