# Reconverse on Windows

Reconverse builds natively on Windows with Microsoft Visual C++ (MSVC). A
Windows build runs **one process**: its PEs are threads in that process, so
`+pe N` gives you N PEs on one machine. There is no communication backend
(LCI and LCW are both off), so a Windows build cannot run across processes or
machines. This build exists mainly so that Charm++, and through it NAMD, can
run on Windows desktops.

This page covers building and testing Reconverse on its own. If you want
Charm++ on Windows, follow `README.windows.md` in Charm++ instead (target
`reconverse-win-x86_64`). That build compiles this repository as its
`contrib/reconverse` submodule, so you do not build Reconverse separately.

## Requirements

- **Visual Studio 2022**, or the Build Tools for Visual Studio 2022, with the
  **Desktop development with C++** workload. This workload provides
  everything the build needs:
  - `cl` and `link`, the compiler and linker
  - `ml64`, the assembler (Boost.Context's context-switch code is MASM), or
    on ARM64 `armasm64`
  - the Windows SDK
  - CMake and Ninja

  For ARM64, also select the **MSVC v143 - VS 2022 C++ ARM64/ARM64EC build
  tools** individual component (it is not part of the workload's defaults).
  On an ARM64 machine the Visual Studio installer offers it as the native
  toolset.

  Tested with Visual Studio 2022 17.12 (MSVC 19.42) and on GitHub's
  `windows-latest` runner. ARM64 is described below as designed; it has not
  yet been run on ARM64 hardware.
- **Git**, for example Git for Windows.

You do not need Cygwin, MPI or libfabric. hwloc is optional: it turns on CPU
affinity (see [CPU affinity](#cpu-affinity)).

## Open a build shell

Reconverse supports two Windows targets, x64 and ARM64. Open the prompt for
the one you build for:

| Target | Machine | Prompt (Start menu) | or run | `where cl` ends in |
|---|---|---|---|---|
| x64 | x64 | **x64 Native Tools Command Prompt for VS 2022** | `vcvarsall.bat x64` | `\Hostx64\x64\cl.exe` |
| ARM64 | ARM64 | **ARM64 Native Tools Command Prompt for VS 2022** | `vcvarsall.bat arm64` | `\Hostarm64\arm64\cl.exe` |
| ARM64 | x64 (cross) | **x64_arm64 Cross Tools Command Prompt for VS 2022** | `vcvarsall.bat x64_arm64` | `\Hostx64\arm64\cl.exe` |

(`vcvarsall.bat` is in `VC\Auxiliary\Build` under the Visual Studio
installation.) Each prompt puts the compiler, the assembler (`ml64` or
`armasm64`), CMake and Ninja on `PATH`, and points `LIB` at the target's
libraries (`um\x64` or `um\arm64` in the Windows SDK). Don't use the plain
"Developer Command Prompt": by default it targets 32-bit x86, which
Reconverse does not support. ARM64EC is not supported either.

Check that the right compiler is on `PATH`:

```bat
where cl
```

A cross build compiles and links, but its programs (the tests included) run
only on an ARM64 machine.

## Build

```bat
git clone https://github.com/charmplusplus/reconverse.git
cd reconverse
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release ^
      -DRECONVERSE_TRY_ENABLE_COMM_LCI2=OFF ^
      -DRECONVERSE_TRY_ENABLE_COMM_LCW=OFF
cmake --build build
```

If you already configured on another branch, or for the other target,
delete `build` first. The target comes from the prompt: CMake reads it from
the compiler (`CMAKE_CXX_COMPILER_ARCHITECTURE_ID`), so the same command
builds x64 in the x64 prompt and ARM64 in either ARM64 prompt. An ARM64
build needs CMake 3.26 or later, the first to know `armasm64`; Visual Studio
2022's CMake is.

Notes:

- **Turn both backends off.** They are on by default, and neither builds on
  Windows. CI configures exactly as shown above.
- **Build type.** Use `-DCMAKE_BUILD_TYPE=Debug` for an unoptimized build. CI
  builds Debug.
- **Generator.** Use Ninja, which is what CI uses. The Visual Studio
  generators have not been tested.
- **hwloc warning.** Without hwloc, configure warns that hwloc was not found
  and CPU affinity is disabled. The build works without it; to add it, see
  [CPU affinity](#cpu-affinity).
- **Library type.** Reconverse is built as a static library. The build also
  produces one executable per test under `build\tests\`.

## Run

No launcher is involved: start the executable directly.

```bat
build\tests\ring\reconverse_ring.exe +pe 4
```

Each test's executable is `build\tests\<name>\reconverse_<name>.exe`. The
runtime options in [README.md](README.md#runtime-options) apply, except those
that need more than one process or a communication backend: `+backend`, and
the `+ipc` family.

## Test

Some tests need more than one process. They run through the multi-process
launcher (`mpirun` by default), which a Windows build has no use for, so
leave them out. CI also leaves out the CCS tests: their server opens a TCP
listening port, and on a desktop Windows Defender Firewall then asks for
administrator approval.

In PowerShell (run `powershell` inside the Native Tools prompt), this
runs every remaining test. It is the same filter CI uses:

```powershell
$tests = (ctest --test-dir build --show-only=json-v1 | ConvertFrom-Json).tests
$skip  = @($tests | Where-Object { -not $_.command -or ($_.command -contains 'mpirun') -or
                                   $_.name -like 'ccs*' } | ForEach-Object { $_.name })
$exclude = '^(' + (($skip | ForEach-Object { [regex]::Escape($_) }) -join '|') + ')$'
ctest --test-dir build --output-on-failure --timeout 120 -E $exclude
```

When the PR was opened, 67 tests ran and passed, and 54 were skipped.

One test, `reduction_many-overflow`, runs through `sh`. GitHub's runner has
Git for Windows' `sh` on `PATH`, but a default Git for Windows install puts
only `Git\cmd` there, so on a desktop the filter usually skips that test too
(66 run, 55 skipped). To run it, add `C:\Program Files\Git\bin` to `PATH`.

## CPU affinity

In a build with [hwloc](https://www.open-mpi.org/projects/hwloc/),
`+setcpuaffinity`, `+pemap` and `+showcpuaffinity` work as on Linux. They are
described under
[CPU affinity](README.md#cpu-affinity-setcpuaffinity-pemap) in README.md.
Without hwloc, the build has no affinity (see [Limitations](#limitations)).

To build with hwloc on x64:

1. Download hwloc's Windows build, for example
   `https://download.open-mpi.org/release/hwloc/v2.13/hwloc-win64-build-2.13.0.zip`
   (the version CI uses), and unpack it. The unpacked directory,
   `hwloc-win64-build-2.13.0`, holds `include\`, `lib\libhwloc.lib` and
   `bin\libhwloc-15.dll`. It is the hwloc install prefix.
2. Point the build at the prefix: set the environment variable `HWLOC` to it,
   or pass `-DHWLOC_ROOT_DIR=<prefix>`. Only that directory is then searched.
   `-DHWLOC_ROOT=<prefix>` adds it to the normal search instead.
3. Configure as under [Build](#build), with
   `-DRECONVERSE_ENABLE_CPU_AFFINITY=ON` added. With that option, configure
   stops with an error if it does not find hwloc, instead of building without
   affinity. When it finds hwloc, it reports that CPU affinity is enabled.
4. Put the prefix's `bin\` on `PATH` before running anything: the programs
   load `libhwloc-15.dll` and do not start without it.

```bat
set HWLOC=C:\hwloc-win64-build-2.13.0
set PATH=%HWLOC%\bin;%PATH%
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release ^
      -DRECONVERSE_ENABLE_CPU_AFFINITY=ON ^
      -DRECONVERSE_TRY_ENABLE_COMM_LCI2=OFF ^
      -DRECONVERSE_TRY_ENABLE_COMM_LCW=OFF
cmake --build build
ctest --test-dir build --output-on-failure --timeout 120 -R cpuaffinity
```

CI builds x64 this way, in a second build, and runs the `cpuaffinity` tests.

hwloc publishes no ARM64 Windows build, and an x64 `libhwloc.lib` cannot be
linked into an ARM64 program. For affinity on ARM64, build hwloc for ARM64
from source and point `HWLOC` at its install prefix. This has not been tested.

## Use Reconverse from your own CMake project

Link against the `reconverse::reconverse` target, as
`tests/standalone_project` does. Set the backend options before Reconverse is
added:

```cmake
include(FetchContent)
FetchContent_Declare(reconverse
  GIT_REPOSITORY https://github.com/charmplusplus/reconverse.git
  GIT_TAG main)
set(RECONVERSE_TRY_ENABLE_COMM_LCI2 OFF CACHE BOOL "")
set(RECONVERSE_TRY_ENABLE_COMM_LCW  OFF CACHE BOOL "")
FetchContent_MakeAvailable(reconverse)   # or add_subdirectory(<checkout>)
target_link_libraries(myprog PRIVATE reconverse::reconverse)
```

Linking against `reconverse` adds two linker options to your executable:

- `/STACK:8388608` gives the main thread an 8 MB stack. PE 0 runs on the main
  thread, and Windows would otherwise give it 1 MB.
- `/DEBUG` writes a `.pdb` next to the `.exe`.

`/DEBUG` does not change the generated code. In non-Debug builds, `/OPT:REF`
and `/OPT:ICF` are added back, because `/DEBUG` would otherwise turn them off.

## What behaves differently on Windows

- **Threads and stacks.** PE threads are created with `_beginthreadex`, with
  8 MB of stack reserved for each. Pages are committed only as the stack
  grows.
- **Timers and locks.** The wall clock uses `GetSystemTimePreciseAsFileTime`,
  which has about 100 ns resolution. Locks are SRW locks, which, like a
  default pthread mutex, are not recursive.
- **Stack traces.** `CmiAbort` and fatal faults print a stack trace. With the
  `.pdb` present, frames show function names; code compiled with debug
  information (`Debug` or `RelWithDebInfo`) also shows file:line. Without the
  `.pdb`, the program's own frames show only module+offset. Keep the `.pdb`
  next to the `.exe` if you want readable traces.
- **Crashes.**
  - A fatal fault (access violation and so on) is reported with the POSIX
    signal it corresponds to, for example `SIGSEGV`, and the process exits
    with the exception code.
  - The Windows Error Reporting and `abort()` dialogs are suppressed, so a
    crashed run exits instead of waiting for someone to close a window.
  - Pass `+truecrash` to leave Windows' default handling in place, for
    example to attach the Visual Studio debugger when the program crashes.
- **Memory usage.** `CmiMemoryUsage()` returns the process's committed
  private bytes, which is what classic Converse reported on Windows.

## Limitations

- **One process only.** There is no LCI or LCW on Windows, so no
  multi-process or multi-machine runs.
- **No shared-memory IPC pool.** `+ipc` has no effect, because the job is
  always a single process. `CmiMakeIpcManager` aborts with a message saying
  so, which is what Charm++ built with `--enable-shmem` calls.
- **CPU affinity needs hwloc.** In a build without hwloc:
  - `+setcpuaffinity` and `+pemap` abort at startup, with a message that the
    build has no hwloc.
  - `+showcpuaffinity` prints that it is disabled.
  - `CmiSetCPUAffinity` returns -1, meaning not supported.
- **More than 64 logical processors.** Windows divides such a host into
  processor groups. CPU affinity has not been run on a host with more than one
  group; see [issue #419](https://github.com/charmplusplus/reconverse/issues/419).
- **CCS.** CCS (`++server`) is left out of Windows test runs, because of the
  firewall prompt described under [Test](#test). Its `ccs` test passed the
  one time it was run by hand.
- **Compiler.** Only MSVC targeting x64 or ARM64 is supported. clang-cl has
  not been tested; the MSVC-specific code paths are keyed to `cl`, not
  clang-cl, and on ARM64 the context-switch sources are in armasm syntax,
  which only Microsoft's `armasm64` assembles. ARM64EC and ARM64X are not
  supported.
- **Toolchain.** MinGW and MSYS2 are not supported.
