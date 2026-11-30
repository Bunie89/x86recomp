#pragma once
// Host platform specifics (Linux, macOS, Windows) that the runtime cannot
// express portably: file timestamps, per-user data, precise sleeps, stack
// switching, fault contexts, host backtraces and thread handles.
// Everything here is behind one interface so the rest of the runtime has
// no #ifdef __linux__ / __APPLE__ / _WIN32.

#include <sys/stat.h>

#include <cfenv>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <string>

#if defined(_WIN32) && (defined(_M_X64) || defined(__x86_64__))
#include <xmmintrin.h>
#endif

namespace recomp::platform {

// ---- files
inline timespec StatAccessTime(const struct stat& st) {
#if defined(_WIN32)
  return timespec{st.st_atime, 0};
#elif defined(__APPLE__)
  return st.st_atimespec;
#else
  return st.st_atim;
#endif
}
inline timespec StatModifyTime(const struct stat& st) {
#if defined(_WIN32)
  return timespec{st.st_mtime, 0};
#elif defined(__APPLE__)
  return st.st_mtimespec;
#else
  return st.st_mtim;
#endif
}

// The per-user data directory, with a trailing separator: $XDG_DATA_HOME,
// $HOME/.local/share (Linux) or $HOME/Library/Application Support (macOS),
// or %LOCALAPPDATA%/%APPDATA% (Windows).
std::string UserDataDir();
// This process's id, for report file names.
unsigned long ProcessId();

// ---- floating point
// Why this thread's floating-point environment is not the default one the
// x87 model's host-double paths rely on (round to nearest, no flush-to-
// zero or denormals-are-zero, no traps), or nullptr. Checks the control
// register (MXCSR on x86-64, FPCR on arm64) and the behaviour itself.
inline const char* HostFpProblem() {
  if (std::fegetround() != FE_TONEAREST) return "rounding mode is not to nearest";
#if defined(_WIN32)
  // The CRT's fenv_t does not expose the MXCSR on Windows; reading it is
  // part of checking that the host FP environment is the default one.
#if defined(_M_X64) || defined(__x86_64__)
  if ((_mm_getcsr() & 0xFFC0u) != 0x1F80u) return "MXCSR is not the default";
#endif
#else
  std::fenv_t env;
  if (std::fegetenv(&env)) return "fegetenv failed";
#if defined(__x86_64__)
  // FTZ (15), RC (13-14), the exception masks (7-12, all set), DAZ (6).
  if ((env.__mxcsr & 0xFFC0u) != 0x1F80u) return "MXCSR is not the default";
#elif defined(__aarch64__)
  // FZ (24), RMode (22-23), the trap enables IDE (15) and IXE..IOE
  // (8-12), and FEAT_AFP's NEP, AH and FIZ (0-2).
  if (env.__fpcr & 0x01C09F07u) return "FPCR is not the default";
#endif
#endif
  volatile double one = 1.0, tiny = 0x1p-1022, denormal = 0x1p-1060;
  if (one + 0x1p-53 != 1.0 || one + 0x1.8p-53 == 1.0 || -one - 0x1.8p-53 == -1.0)
    return "rounding is not to nearest even";
  if (tiny / 4 == 0) return "denormal results are flushed to zero";
  if (denormal * 0x1p100 == 0) return "denormal operands are treated as zero";
  return nullptr;
}

// ---- time
// Thread-safe broken-down time (POSIX *_r, Windows *_s); false if the
// time is outside the host's representable range.
bool GmTime(time_t t, struct tm* out);
bool LocalTime(time_t t, struct tm* out);
// struct tm (UTC) -> time_t (POSIX timegm, Windows _mkgmtime).
time_t TimeGm(struct tm* t);
// The local UTC offset in seconds at time t and the current zone name.
long LocalUtcOffsetSeconds(time_t t);
std::string LocalTimeZoneName();

// The host's monotonic clock in nanoseconds (not a guest tick counter).
uint64_t MonotonicNs();
// Sleeps until MonotonicNs() reaches t, without spinning. On an idle
// host it wakes within some tens of microseconds of t (POSIX: absolute
// clock_nanosleep with the thread's timer slack at 1 us; Windows: a
// high-resolution waitable timer; macOS: mach_wait_until with the thread
// real-time while it waits).
void SleepUntilNs(uint64_t t);
// The same absolute deadline, but without changing this thread's
// scheduling class: for a thread that called SetThreadRealTime, whose own
// policy a temporary one would overwrite.
void WaitUntilNs(uint64_t t);

// ---- threads
// Gives the calling thread the host scheduling class for a Windows thread
// priority (THREAD_PRIORITY_*: -15 idle .. 15 time critical). macOS: QoS
// classes, user-interactive for highest and time critical (an audio
// engine's thread), utility below normal. Linux: lower priorities only
// (a nicer nice value; raising needs privileges).
void SetThreadPriorityClass(int win_priority);
// A host scheduling class chosen for what a thread does (GameConfig::
// thread_qos). On Apple silicon the QoS class is the only say a process
// has in where a thread runs: user-interactive and user-initiated prefer
// performance cores, utility prefers efficiency cores. `relative` (-15..0)
// ranks a thread below others of its class (a frame's job workers below
// the threads that wait for them). Linux: utility is a nicer nice value;
// the others leave the thread as it is (raising needs privileges).
struct ThreadQos {
  enum Class : uint8_t { kUtility, kUserInitiated, kUserInteractive };
  Class cls = kUserInitiated;
  int relative = 0;
};
// Gives the calling thread class q.
void SetThreadQos(ThreadQos q);
// The calling thread's host scheduling class, for logs ("user-interactive",
// "utility -5", ...; "n/a" where there are none). Valid until the thread
// calls it again.
const char* ThreadQosName();
// Names the calling thread where the host has names (a debugger, Instruments,
// the stack and fault reports); at most 15 bytes are kept.
void SetThreadName(const char* name);
// Makes the calling thread real-time, as an audio render thread is: it is
// woken every period_ns and may compute for computation_ns of it, done by
// constraint_ns (macOS: a Mach time-constraint policy, preemptible; the
// values are clamped to computation <= constraint <= period). Linux: not
// attempted without privileges, false. True if the host granted it.
bool SetThreadRealTime(uint64_t period_ns, uint64_t computation_ns, uint64_t constraint_ns);

// ---- stacks
// Runs fn() on a new stack of `size` bytes on the calling thread and
// returns when it does (the process main thread must stay the UI thread,
// but the guest needs a bigger stack than the OS gives it). On Windows
// this uses a fiber; elsewhere an anonymous mapping switched to with
// getcontext/makecontext.
void RunOnStack(size_t size, void (*fn)());

// Starts fn(arg) on a detached host thread with the given stack reserve.
// Returns false if the thread could not be created.
bool StartHostThread(size_t stack_size, void* (*fn)(void*), void* arg);

// ---- threads (watchdog reporting)
using ThreadRef = uintptr_t;
ThreadRef CurrentThreadRef();
// Asks another host thread to write its backtrace (POSIX: SIGUSR2);
// false when the platform has no such mechanism.
bool InterruptThread(ThreadRef ref);
// The current thread's host name, for fault and hang reports.
void ThreadName(char* buf, size_t size);

// ---- host reports
// Writes the current thread's host call chain to `out` (lifted functions
// appear as addresses; symbolise offline).
void PrintHostBacktrace(FILE* out);

// ---- faults
// The `uc` passed to ReadFaultContext/RedirectToCall is a signal context
// on POSIX and an EXCEPTION_POINTERS* on Windows.
struct FaultContext {
  bool write_known = false;  // whether `write` comes from the CPU
  bool write = false;
  uintptr_t pc = 0;
  // Return address of the faulting function's caller as far as the
  // registers show it: [sp] on x86-64 at a call through null, the link
  // register on arm64. 0 when unknown.
  uintptr_t caller = 0;
  // The frame pointer and stack pointer then (0 when unknown): the fault
  // report walks the interrupted thread's frames from them.
  uintptr_t fp = 0, sp = 0;
};
FaultContext ReadFaultContext(const void* uc);

// Whether a C++ exception thrown inside a fault handler unwinds through
// the signal frame into the interrupted code. glibc's unwinder steps
// through the kernel's signal trampoline; Darwin's and Windows' do not.
#if defined(_WIN32) || defined(__APPLE__)
inline constexpr bool kThrowThroughSignalFrames = false;
#else
inline constexpr bool kThrowThroughSignalFrames = true;
#endif

// Where kThrowThroughSignalFrames is false: makes the interrupted thread
// resume, when the handler returns, in fn() as if the faulting instruction
// had called it. An exception fn() throws then unwinds through the
// faulting function like one thrown by a call made there. False if this
// host has no implementation.
bool RedirectToCall(void* uc, void (*fn)());

}  // namespace recomp::platform
