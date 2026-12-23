/* Stack traces for CmiAbort and for fatal signals.
 *
 * CmiPrintStackTrace prints the calling thread's stack to stderr, one frame
 * per line with demangled names resolved through dladdr. It runs in ordinary
 * context (the CmiAbort path), so it may allocate.
 *
 * The fatal-signal handler (SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT) uses
 * only backtrace_symbols_fd, which allocates nothing, then re-raises the
 * signal with its default disposition restored, so the exit status and any
 * core dump are those of the original fault. A std::terminate handler turns
 * an uncaught C++ exception into a CmiAbort with the exception's text.
 * +truecrash leaves the handlers uninstalled, for a debugger or a core dump
 * that should see the fault first-hand.
 *
 * Symbols inside the executable itself resolve on Linux only when it is
 * linked with -rdynamic (reconverse's CMake interface adds it to consumers);
 * otherwise a frame shows the object and an address for addr2line.
 *
 * Every frame but the faulting instruction is a return address: the
 * instruction after a call. Where the call is the last instruction of its
 * function, as it is wherever the callee never returns (CmiAbort, or anything
 * that always ends in it), that address is the first byte of the next
 * function, and looking it up names the wrong one. So return addresses are
 * looked up one byte back, inside the call instruction, as debuggers do.
 * 
 * need to do in future: handle possibility of stack overflow in user level threads
 * when implementing AMPI on Reconverse
 */
#include "converse_internal.h"

#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>

static const int kMaxFrames = 64;

// Not inlined, so that each skips exactly its own frame.
#ifdef _MSC_VER
#define CMI_NOINLINE __declspec(noinline)
#else
#define CMI_NOINLINE __attribute__((noinline))
#endif

// CmiCaptureStack and CmiPrintStack are per platform, below.
CMI_NOINLINE void CmiPrintStackTrace(int nSkip) {
  void *frames[kMaxFrames];
  // + 1: this function's own frame
  const int n = CmiCaptureStack(frames, kMaxFrames, nSkip + 1);
  fprintf(stderr, "[%d] Stack trace (most recent call first):\n", CmiMyPe());
  CmiPrintStack(frames, n);
}

// std::terminate: an exception no code caught (inside LCI's progress, for
// example) ends the run through CmiAbort, so its text is printed and the
// launcher ends every process.
static void uncaughtExceptionHandler() {
  std::exception_ptr e = std::current_exception();
  if (e) {
    try {
      std::rethrow_exception(e);
    } catch (const std::exception &x) {
      CmiAbort("uncaught C++ exception: %s\n", x.what());
    } catch (...) {
      CmiAbort("uncaught C++ exception, not a std::exception\n");
    }
  }
  CmiAbort("std::terminate called without an exception\n");
}

// The handler std::set_terminate replaced, for CmiRestoreTerminateHandler;
// null until CmiInitCrashHandlers installs ours.
static std::terminate_handler g_previousTerminate = nullptr;
static bool g_terminateInstalled = false;

static void installTerminateHandler() {
  g_previousTerminate = std::set_terminate(uncaughtExceptionHandler);
  g_terminateInstalled = true;
}

void CmiInstallThreadTerminateHandler() {
  if (g_terminateInstalled) std::set_terminate(uncaughtExceptionHandler);
}

void CmiAbortCaughtException() {
  if (!g_terminateInstalled) std::terminate(); // +truecrash
  uncaughtExceptionHandler();
}

void CmiRestoreTerminateHandler() {
  if (g_terminateInstalled) std::set_terminate(g_previousTerminate);
}

#ifdef _WIN32
/* Windows: frames come from CaptureStackBackTrace and are named through
 * DbgHelp, which finds function names (and, when the program was linked with
 * a PDB, files and lines); a frame it cannot name shows module+offset for
 * lookup in a debugger. Fatal faults arrive as structured exceptions rather
 * than signals, so an unhandled-exception filter stands in for the signal
 * handler, and the Windows Error Reporting and abort() dialogs are turned off
 * so that a crashed run exits instead of waiting for someone to click. */
#include "win32_compat.h"
#include <dbghelp.h>
#pragma comment(lib, "dbghelp.lib")

// DbgHelp is single-threaded.
static SRWLOCK symLock = SRWLOCK_INIT;
static bool symReady = false;

// The first nExact frames are instructions (the faulting one); the rest are
// return addresses, looked up one byte back (see the top of this file).
static void printFrames(void *const *frames, int n, int nExact) {
  HANDLE proc = GetCurrentProcess();
  AcquireSRWLockExclusive(&symLock);
  if (!symReady) {
    SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS | SYMOPT_LOAD_LINES);
    symReady = SymInitialize(proc, NULL, TRUE) != FALSE;
  }
  alignas(SYMBOL_INFO) char symBuf[sizeof(SYMBOL_INFO) + 256];
  for (int i = 0; i < n; i++) {
    const DWORD64 addr = (DWORD64)(uintptr_t)frames[i];
    const DWORD64 lookup = i < nExact ? addr : addr - 1;
    char module[MAX_PATH] = "?";
    HMODULE hmod = NULL;
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                               GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           (LPCSTR)(uintptr_t)lookup, &hmod) &&
        GetModuleFileNameA(hmod, module, sizeof module)) {
      const char *slash = strrchr(module, '\\');
      if (slash) memmove(module, slash + 1, strlen(slash + 1) + 1);
    }
    SYMBOL_INFO *sym = (SYMBOL_INFO *)symBuf;
    memset(sym, 0, sizeof(SYMBOL_INFO));
    sym->SizeOfStruct = sizeof(SYMBOL_INFO);
    sym->MaxNameLen = 255;
    DWORD64 symOff = 0;
    IMAGEHLP_LINE64 line;
    memset(&line, 0, sizeof line);
    line.SizeOfStruct = sizeof line;
    DWORD lineOff = 0;
    if (symReady && SymFromAddr(proc, lookup, &symOff, sym)) {
      // The offset printed is the address printed, not the one looked up.
      symOff += addr - lookup;
      if (SymGetLineFromAddr64(proc, lookup, &lineOff, &line))
        fprintf(stderr, "[%d]   #%-2d %s (%s) [%s:%lu]\n", CmiMyPe(), i,
                sym->Name, module, line.FileName, (unsigned long)line.LineNumber);
      else
        fprintf(stderr, "[%d]   #%-2d %s+0x%llx (%s) [%p]\n", CmiMyPe(), i,
                sym->Name, (unsigned long long)symOff, module, frames[i]);
    } else {
      fprintf(stderr, "[%d]   #%-2d ?? (%s+0x%llx) [%p]\n", CmiMyPe(), i, module,
              (unsigned long long)(addr - (DWORD64)(uintptr_t)hmod), frames[i]);
    }
  }
  ReleaseSRWLockExclusive(&symLock);
  fflush(stderr);
}

CMI_NOINLINE int CmiCaptureStack(void **frames, int max, int nSkip) {
  // into a local array first, so that the capture is not a tail call
  void *all[kMaxFrames];
  const int n = CaptureStackBackTrace((DWORD)(nSkip + 1), kMaxFrames, all, NULL);
  int k = 0;
  for (; k < n && k < max; k++) frames[k] = all[k];
  return k;
}

void CmiPrintStack(void *const *frames, int n) { printFrames(frames, n, 0); }

// The exception, and the POSIX signal the same fault raises elsewhere, so
// that a report reads (and greps) the same on every platform.
static const char *exceptionName(DWORD code, const char **signame) {
  switch (code) {
  case EXCEPTION_ACCESS_VIOLATION: *signame = "SIGSEGV"; return "access violation";
  case EXCEPTION_STACK_OVERFLOW: *signame = "SIGSEGV"; return "stack overflow";
  case EXCEPTION_IN_PAGE_ERROR: *signame = "SIGBUS"; return "in-page error";
  case EXCEPTION_DATATYPE_MISALIGNMENT: *signame = "SIGBUS"; return "misaligned data";
  case EXCEPTION_ILLEGAL_INSTRUCTION: *signame = "SIGILL"; return "illegal instruction";
  case EXCEPTION_PRIV_INSTRUCTION: *signame = "SIGILL"; return "privileged instruction";
  case EXCEPTION_INT_DIVIDE_BY_ZERO: *signame = "SIGFPE"; return "integer divide by zero";
  default: *signame = "signal"; return "exception";
  }
}

// The filter SetUnhandledExceptionFilter replaced (the CRT's), or null.
static LPTOP_LEVEL_EXCEPTION_FILTER g_previousFilter = nullptr;

// The frames of the faulting thread, walked by DbgHelp from the context the
// exception recorded: the faulting instruction first, then return addresses.
// Returns 0 when this CPU has no walk here.
static int walkFaultStack(const CONTEXT *faultCtx, void **frames, int max) {
#if defined(_M_ARM64) || defined(_M_X64)
  CONTEXT ctx = *faultCtx;  // StackWalk64 updates the context as it goes
  STACKFRAME64 sf;
  memset(&sf, 0, sizeof sf);
#if defined(_M_ARM64)
  const DWORD machine = IMAGE_FILE_MACHINE_ARM64;
  sf.AddrPC.Offset = ctx.Pc;
  sf.AddrStack.Offset = ctx.Sp;
  sf.AddrFrame.Offset = ctx.Fp;
#else
  const DWORD machine = IMAGE_FILE_MACHINE_AMD64;
  sf.AddrPC.Offset = ctx.Rip;
  sf.AddrStack.Offset = ctx.Rsp;
  sf.AddrFrame.Offset = ctx.Rbp;
#endif
  sf.AddrPC.Mode = sf.AddrStack.Mode = sf.AddrFrame.Mode = AddrModeFlat;
  HANDLE proc = GetCurrentProcess();
  HANDLE thread = GetCurrentThread();
  int n = 0;
  AcquireSRWLockExclusive(&symLock);
  if (!symReady) {
    SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS | SYMOPT_LOAD_LINES);
    symReady = SymInitialize(proc, NULL, TRUE) != FALSE;
  }
  if (symReady) {
    while (n < max && StackWalk64(machine, proc, thread, &sf, &ctx, NULL,
                                  SymFunctionTableAccess64, SymGetModuleBase64,
                                  NULL)) {
      if (sf.AddrPC.Offset == 0) break;
      frames[n++] = (void *)(uintptr_t)sf.AddrPC.Offset;
    }
  }
  ReleaseSRWLockExclusive(&symLock);
  return n;
#else
  (void)faultCtx; (void)frames; (void)max;
  return 0;
#endif
}

static LONG WINAPI fatalExceptionFilter(EXCEPTION_POINTERS *ep) {
  const EXCEPTION_RECORD *rec = ep->ExceptionRecord;
  // An uncaught C++ exception: the CRT's filter calls std::terminate
  if (rec->ExceptionCode == 0xE06D7363 && g_previousFilter != nullptr)
    return g_previousFilter(ep);
  const char *signame;
  const char *what = exceptionName(rec->ExceptionCode, &signame);
  fprintf(stderr, "[%d] Fatal signal (%s): %s, exception 0x%08lx at %p",
          CmiMyPe(), signame, what, (unsigned long)rec->ExceptionCode,
          rec->ExceptionAddress);
  if (rec->ExceptionCode == EXCEPTION_ACCESS_VIOLATION &&
      rec->NumberParameters >= 2)
    fprintf(stderr, " (%s address %p)",
            rec->ExceptionInformation[0] == 0   ? "reading"
            : rec->ExceptionInformation[0] == 8 ? "executing"
                                                : "writing",
            (void *)rec->ExceptionInformation[1]);
  fprintf(stderr, "\n");
  // A stack overflow leaves too little stack to walk safely.
  if (rec->ExceptionCode != EXCEPTION_STACK_OVERFLOW) {
    void *frames[kMaxFrames];
    fprintf(stderr, "[%d] Stack trace (most recent call first):\n", CmiMyPe());
    // Walk the faulting thread's stack from the CPU context the exception
    // recorded, so the first frame is the faulting instruction itself. This
    // avoids unwinding through the exception dispatcher's own frames, which
    // CaptureStackBackTrace cannot do on ARM64 from inside the filter.
    const int n = walkFaultStack(ep->ContextRecord, frames, kMaxFrames);
    if (n > 0) {
      printFrames(frames, n, 1);
    } else {
      // No context walk (unknown CPU): fall back to the current stack,
      // starting at the faulting instruction when it can be found.
      const int m = CaptureStackBackTrace(0, kMaxFrames, frames, NULL);
      int first = 0;
      bool found = false;
      for (int i = 0; i < m; i++)
        if (frames[i] == rec->ExceptionAddress) {
          first = i;
          found = true;
          break;
        }
      printFrames(frames + first, m - first, found ? 1 : 0);
    }
  }
  fflush(stderr);
  // End the process with the exception code, as the default handling would,
  // but without Windows Error Reporting.
  TerminateProcess(GetCurrentProcess(), (UINT)rec->ExceptionCode);
  return EXCEPTION_CONTINUE_SEARCH;
}

static void abortSignalHandler(int sig) {
  fprintf(stderr, "[%d] Fatal signal %d (SIGABRT); stack trace (most recent "
                  "call first):\n", CmiMyPe(), sig);
  CmiPrintStackTrace(1);
  signal(SIGABRT, SIG_DFL);
  raise(sig);
}

void CmiInitCrashHandlers(char **argv) {
  if (CmiGetArgFlagDesc(argv, "+truecrash",
                        "Leave fatal signals uncaught: no stack trace, the "
                        "original fault reaches the debugger or core dump"))
    return;
  installTerminateHandler();
  // No "abort() has been called" or fault-reporting dialog box: a crashed
  // run on a desktop must still exit by itself.
  _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
  SetErrorMode(GetErrorMode() | SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
  g_previousFilter = SetUnhandledExceptionFilter(fatalExceptionFilter);
  signal(SIGABRT, abortSignalHandler);
}

#else /* !_WIN32 */

#include <cxxabi.h>
#include <dlfcn.h>
#include <execinfo.h>
#include <unistd.h>
#ifdef __linux__
#include <sys/ucontext.h>
#endif

// Frames are return addresses (see the top of this file).
void CmiPrintStack(void *const *frames, int n) {
  for (int i = 0; i < n; i++) {
    Dl_info info;
    const char *name = nullptr;
    const char *object = "?";
    char *demangled = nullptr;
    // A return address: look it up one byte back (see the top of this file).
    if (dladdr((char *)frames[i] - 1, &info)) {
      if (info.dli_sname) {
        int status = 0;
        demangled = abi::__cxa_demangle(info.dli_sname, nullptr, nullptr, &status);
        name = (status == 0 && demangled) ? demangled : info.dli_sname;
      }
      if (info.dli_fname) {
        const char *slash = strrchr(info.dli_fname, '/');
        object = slash ? slash + 1 : info.dli_fname;
      }
    }
    fprintf(stderr, "[%d]   #%-2d %s (%s) [%p]\n", CmiMyPe(), i,
            name ? name : "??", object, frames[i]);
    free(demangled);
  }
  fflush(stderr);
}

CMI_NOINLINE int CmiCaptureStack(void **frames, int max, int nSkip) {
  void *all[kMaxFrames];
  const int n = backtrace(all, kMaxFrames);
  nSkip += 1; // this function's own frame
  int k = 0;
  for (int i = nSkip; i < n && k < max; i++) frames[k++] = all[i];
  return k;
}

static const char *signalName(int sig) {
  switch (sig) {
  case SIGSEGV: return "SIGSEGV";
  case SIGBUS: return "SIGBUS";
  case SIGILL: return "SIGILL";
  case SIGFPE: return "SIGFPE";
  case SIGABRT: return "SIGABRT";
  default: return "signal";
  }
}

// The instruction that faulted, from the signal's saved context, or null on a
// platform whose context layout this file does not know.
static void *faultingInstruction(void *context) {
  ucontext_t *uc = (ucontext_t *)context;
#if defined(__APPLE__) && defined(__aarch64__)
  return (void *)__darwin_arm_thread_state64_get_pc(uc->uc_mcontext->__ss);
#elif defined(__APPLE__) && defined(__x86_64__)
  return (void *)uc->uc_mcontext->__ss.__rip;
#elif defined(__linux__) && defined(__x86_64__)
  return (void *)uc->uc_mcontext.gregs[REG_RIP];
#elif defined(__linux__) && defined(__aarch64__)
  return (void *)uc->uc_mcontext.pc;
#else
  (void)uc;
  return nullptr;
#endif
}

static void fatalSignalHandler(int sig, siginfo_t *, void *context) {
  // Async-signal-safe only: no malloc, no stdio.
  char line[96];
  int len = snprintf(line, sizeof line,
                     "[%d] Fatal signal %d (%s); stack trace (most recent call first):\n",
                     CmiMyPe(), sig, signalName(sig));
  if (len > 0) {
    ssize_t w = write(STDERR_FILENO, line, (size_t)len);
    (void)w;
  }
  void *frames[kMaxFrames];
  const int n = backtrace(frames, kMaxFrames);
  // frames[0] is this handler and frames[1] the trampoline that called it;
  // they are left as they are (on Linux the handler returns to the first byte
  // of __restore_rt, so one byte back would miss the trampoline). The
  // interrupted thread's frames follow. Each is
  // a return address, looked up one byte back (see the top of this file),
  // except the faulting instruction itself where the unwinder reports it, as
  // glibc's does and macOS's does not: one byte back from a fault in a
  // function's first instruction would name the function before it. Without
  // the saved context, frames[2] is assumed to be that instruction.
  // backtrace_symbols_fd prints the addresses it is given, so return
  // addresses appear one byte back, inside their call instructions.
  void *const pc = faultingInstruction(context);
  for (int i = 2; i < n; i++)
    if (pc ? frames[i] != pc : i > 2)
      frames[i] = (char *)frames[i] - 1;
  backtrace_symbols_fd(frames, n, STDERR_FILENO);
  // SA_RESETHAND has restored the default disposition; re-raise so the
  // process ends the way the fault would have ended it.
  raise(sig);
}

void CmiInitCrashHandlers(char **argv) {
  if (CmiGetArgFlagDesc(argv, "+truecrash",
                        "Leave fatal signals uncaught: no stack trace, the "
                        "original fault reaches the debugger or core dump"))
    return;
  installTerminateHandler();
  struct sigaction sa;
  memset(&sa, 0, sizeof sa);
  sa.sa_sigaction = fatalSignalHandler;
  sigemptyset(&sa.sa_mask);
  sa.sa_flags = SA_SIGINFO | SA_RESETHAND | SA_NODEFER;
  const int signals[] = {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT};
  for (int s : signals)
    sigaction(s, &sa, nullptr);
}

#endif /* _WIN32 */
