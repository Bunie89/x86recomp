// Host platform specifics; see platform.h.

#if defined(__APPLE__)
// Darwin hides the (deprecated, still working) ucontext routines unless
// _XOPEN_SOURCE is set, and _XOPEN_SOURCE hides the BSD API unless
// _DARWIN_C_SOURCE is set too.
#define _XOPEN_SOURCE 700
#define _DARWIN_C_SOURCE
#endif

#include "runtime/platform.h"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <process.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <string>
#else
#include <errno.h>
#include <execinfo.h>
#include <pthread.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>

#if defined(__APPLE__)
#include <TargetConditionals.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach/thread_policy.h>
#else
#include <sys/prctl.h>
#endif
#endif

namespace recomp::platform {

#if defined(_WIN32)

namespace {

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif

struct Timer {
  HANDLE h = nullptr;
  Timer() {
    h = CreateWaitableTimerExW(nullptr, nullptr,
                               CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                               TIMER_ALL_ACCESS);
    if (!h) h = CreateWaitableTimerW(nullptr, FALSE, nullptr);
  }
  ~Timer() {
    if (h) CloseHandle(h);
  }
};

thread_local Timer t_timer;
thread_local char t_thread_name[32] = {};
thread_local LPVOID t_return_fiber = nullptr;

struct FiberStart {
  void (*fn)();
};

VOID CALLBACK FiberEntry(LPVOID param) {
  auto* s = static_cast<FiberStart*>(param);
  s->fn();
  SwitchToFiber(t_return_fiber);
}

struct ThreadStart {
  void* (*fn)(void*);
  void* arg;
};

unsigned __stdcall ThreadEntry(void* param) {
  auto* s = static_cast<ThreadStart*>(param);
  void* r = s->fn(s->arg);
  delete s;
  return unsigned(uintptr_t(r));
}

// MMCSS ("Pro Audio") is Windows' real-time audio class. avrt.dll is
// loaded dynamically: it is present on every supported Windows, but the
// runtime should still start (and report false) where it is not.
struct Mmcss {
  HANDLE task = nullptr;
  HMODULE avrt = nullptr;
  BOOL(WINAPI* set_priority)(HANDLE, int) = nullptr;
  BOOL(WINAPI* revert)(HANDLE) = nullptr;
  ~Mmcss() {
    if (task && revert) revert(task);
  }
};

thread_local Mmcss t_mmcss;

}  // namespace

std::string UserDataDir() {
  if (const char* x = std::getenv("LOCALAPPDATA"); x && *x)
    return std::string(x) + "\\";
  if (const char* x = std::getenv("APPDATA"); x && *x)
    return std::string(x) + "\\";
  return ".\\";
}

unsigned long ProcessId() { return GetCurrentProcessId(); }

bool GmTime(time_t t, struct tm* out) {
  std::memset(out, 0, sizeof *out);
  return gmtime_s(out, &t) == 0;
}
bool LocalTime(time_t t, struct tm* out) {
  std::memset(out, 0, sizeof *out);
  return localtime_s(out, &t) == 0;
}
time_t TimeGm(struct tm* t) { return _mkgmtime(t); }
long LocalUtcOffsetSeconds(time_t t) {
  struct tm lt{};
  if (!LocalTime(t, &lt)) return 0;
  return long(t - TimeGm(&lt));
}
std::string LocalTimeZoneName() {
  TIME_ZONE_INFORMATION tzi{};
  const DWORD r = GetTimeZoneInformation(&tzi);
  const wchar_t* name =
      (r == TIME_ZONE_ID_DAYLIGHT) ? tzi.DaylightName : tzi.StandardName;
  char buf[128] = {};
  WideCharToMultiByte(CP_UTF8, 0, name, -1, buf, sizeof buf, nullptr, nullptr);
  return buf[0] ? buf : "UTC";
}

uint64_t MonotonicNs() {
  static const uint64_t freq = [] {
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    return uint64_t(f.QuadPart);
  }();
  LARGE_INTEGER c;
  QueryPerformanceCounter(&c);
  const uint64_t ticks = uint64_t(c.QuadPart);
  return (ticks / freq) * 1000000000ull + (ticks % freq) * 1000000000ull / freq;
}

void SleepUntilNs(uint64_t t) {
  for (;;) {
    const uint64_t now = MonotonicNs();
    if (now >= t) return;
    const uint64_t remaining = t - now;
    if (!t_timer.h) {
      // No waitable timer: sleep the remaining whole milliseconds and
      // spin only for the last one.
      const DWORD ms = DWORD((remaining + 999999) / 1000000);
      Sleep(ms);
      continue;
    }
    // Negative: relative to now, in 100 ns units.
    const uint64_t ticks = remaining / 100 + 1;
    LARGE_INTEGER due;
    due.QuadPart = -LONGLONG(std::min<uint64_t>(ticks, 0x7FFFFFFFFFFFFFFFull));
    if (!SetWaitableTimer(t_timer.h, &due, 0, nullptr, nullptr, FALSE)) {
      Sleep(DWORD(remaining / 1000000));
      return;
    }
    WaitForSingleObject(t_timer.h, INFINITE);
  }
}

void WaitUntilNs(uint64_t t) { SleepUntilNs(t); }

void RunOnStack(size_t size, void (*fn)()) {
  LPVOID caller = ConvertThreadToFiber(nullptr);
  const bool converted = caller != nullptr;
  if (!converted) {
    if (GetLastError() != ERROR_ALREADY_FIBER) {
      std::fprintf(stderr, "platform::RunOnStack: ConvertThreadToFiber failed (%lu)\n",
                   static_cast<unsigned long>(GetLastError()));
      std::abort();
    }
    caller = GetCurrentFiber();
  }
  FiberStart s{fn};
  LPVOID fiber = CreateFiberEx(0, size, FIBER_FLAG_FLOAT_SWITCH, FiberEntry, &s);
  if (!fiber) {
    std::fprintf(stderr, "platform::RunOnStack: CreateFiberEx failed (%lu)\n",
                 static_cast<unsigned long>(GetLastError()));
    if (converted) ConvertFiberToThread();
    std::abort();
  }
  LPVOID saved = t_return_fiber;
  t_return_fiber = caller;
  SwitchToFiber(fiber);
  t_return_fiber = saved;
  DeleteFiber(fiber);
  if (converted) ConvertFiberToThread();
}

bool StartHostThread(size_t stack_size, void* (*fn)(void*), void* arg) {
  auto* s = new ThreadStart{fn, arg};
  const unsigned reserve = stack_size > 0xFFFFFFFFu ? 0xFFFFFFFFu : unsigned(stack_size);
  uintptr_t h = _beginthreadex(nullptr, reserve, ThreadEntry, s,
                               STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
  if (!h) {
    delete s;
    return false;
  }
  CloseHandle(reinterpret_cast<HANDLE>(h));
  return true;
}

ThreadRef CurrentThreadRef() { return ThreadRef(GetCurrentThreadId()); }

bool InterruptThread(ThreadRef) { return false; }

void ThreadName(char* buf, size_t size) {
  if (t_thread_name[0]) {
    std::snprintf(buf, size, "%s", t_thread_name);
    return;
  }
  std::snprintf(buf, size, "win32-%lu",
                static_cast<unsigned long>(GetCurrentThreadId()));
}

void PrintHostBacktrace(FILE* out) {
  void* frames[64];
  const USHORT n = CaptureStackBackTrace(1, 64, frames, nullptr);
  for (USHORT i = 0; i < n; i++) std::fprintf(out, "  %p\n", frames[i]);
}

void SetThreadPriorityClass(int p) {
  p = std::clamp(p, -15, 15);
  SetThreadPriority(GetCurrentThread(), p);
}

void SetThreadQos(ThreadQos q) {
  int base = q.cls == ThreadQos::kUserInteractive ? 2
             : q.cls == ThreadQos::kUserInitiated ? 0
                                                 : -1;
  int rel = q.relative > 0 ? 0 : q.relative < -15 ? -15 : q.relative;
  SetThreadPriority(GetCurrentThread(), std::clamp(base + rel, -15, 15));
}

const char* ThreadQosName() {
  static thread_local char buf[32];
  const int p = GetThreadPriority(GetCurrentThread());
  const char* name = p >= 2 ? "time-critical"
                     : p == 1 ? "highest"
                     : p == 0 ? "normal"
                     : p == -1 ? "below-normal"
                     : p == -2 ? "lowest"
                               : "idle";
  std::snprintf(buf, sizeof buf, "%s (%d)", name, p);
  return buf;
}

void SetThreadName(const char* name) {
  std::snprintf(t_thread_name, sizeof t_thread_name, "%s", name);
  // Windows 10+: also give the debugger a name.
  using SetDescription = HRESULT(WINAPI*)(HANDLE, PCWSTR);
  static SetDescription set_description = [] {
    HMODULE k32 = GetModuleHandleW(L"kernel32.dll");
    return k32 ? reinterpret_cast<SetDescription>(
                     GetProcAddress(k32, "SetThreadDescription"))
               : SetDescription(nullptr);
  }();
  if (set_description) {
    wchar_t wide[64] = {};
    MultiByteToWideChar(CP_UTF8, 0, name, -1, wide, 64);
    set_description(GetCurrentThread(), wide);
  }
}

bool SetThreadRealTime(uint64_t, uint64_t, uint64_t) {
  if (t_mmcss.task) return true;
  if (!t_mmcss.avrt) {
    t_mmcss.avrt = LoadLibraryW(L"avrt.dll");
    if (!t_mmcss.avrt) return false;
    t_mmcss.set_priority = reinterpret_cast<decltype(t_mmcss.set_priority)>(
        GetProcAddress(t_mmcss.avrt, "AvSetMmThreadPriority"));
    t_mmcss.revert = reinterpret_cast<decltype(t_mmcss.revert)>(
        GetProcAddress(t_mmcss.avrt, "AvRevertMmThreadCharacteristics"));
    using SetCharacteristics = HANDLE(WINAPI*)(LPCWSTR, LPDWORD);
    auto set_characteristics = reinterpret_cast<SetCharacteristics>(
        GetProcAddress(t_mmcss.avrt, "AvSetMmThreadCharacteristicsW"));
    if (!set_characteristics || !t_mmcss.set_priority || !t_mmcss.revert)
      return false;
    DWORD index = 0;
    t_mmcss.task = set_characteristics(L"Pro Audio", &index);
  }
  if (!t_mmcss.task) return false;
  // AVRT_PRIORITY_CRITICAL = 2.
  t_mmcss.set_priority(t_mmcss.task, 2);
  return true;
}

FaultContext ReadFaultContext(const void* uc) {
  FaultContext f;
  const auto* ep = static_cast<const EXCEPTION_POINTERS*>(uc);
  if (!ep || !ep->ExceptionRecord || !ep->ContextRecord) return f;
  const CONTEXT& c = *ep->ContextRecord;
  f.write_known = ep->ExceptionRecord->NumberParameters >= 2;
  if (f.write_known)
    f.write = ep->ExceptionRecord->ExceptionInformation[0] == 1;  // write
  f.pc = uintptr_t(c.Rip);
  f.fp = uintptr_t(c.Rbp);
  f.sp = uintptr_t(c.Rsp);
  // The return address is the top of the interrupted stack. Reading it
  // through the kernel also copes with an unusable stack pointer.
  uintptr_t caller = 0;
  SIZE_T got = 0;
  if (ReadProcessMemory(GetCurrentProcess(),
                        reinterpret_cast<const void*>(uintptr_t(c.Rsp)),
                        &caller, sizeof caller, &got) &&
      got == sizeof caller)
    f.caller = caller;
  return f;
}

bool RedirectToCall(void* uc, void (*fn)()) {
  auto* ep = static_cast<EXCEPTION_POINTERS*>(uc);
  if (!ep || !ep->ContextRecord) return false;
  CONTEXT& c = *ep->ContextRecord;
  const uintptr_t fault_pc = uintptr_t(c.Rip);
  // Enter fn as if the faulting instruction had called it: its return
  // address is inside the faulting function, so an exception unwinds
  // through that function's frame. Win64 expects rsp % 16 == 8 at entry.
  const uintptr_t sp = (uintptr_t(c.Rsp) & ~uintptr_t(15)) - sizeof(uintptr_t);
  SIZE_T written = 0;
  if (!WriteProcessMemory(GetCurrentProcess(), reinterpret_cast<void*>(sp),
                          &fault_pc, sizeof fault_pc, &written) ||
      written != sizeof fault_pc)
    return false;
  c.Rsp = sp;
  c.Rip = uintptr_t(fn);
  return true;
}

#else  // POSIX

namespace {
ucontext_t g_caller_ctx, g_stack_ctx;
}

#if defined(__APPLE__) && defined(__aarch64__) && TARGET_OS_IPHONE
// iOS / tvOS: the ucontext routines are there but swapcontext returns at
// once, so the switch to the private stack is done here: sp moves to its
// top, fn runs, sp comes back. fn is an ordinary call (frame records and
// unwind info as usual); everything the AAPCS64 lets it clobber is listed.
void RunOnStack(size_t size, void (*fn)()) {
  void* stack = mmap(nullptr, size, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
  if (stack == MAP_FAILED) {
    std::fprintf(stderr, "platform::RunOnStack: cannot allocate a %zu byte stack\n", size);
    std::abort();
  }
  const uintptr_t top = (reinterpret_cast<uintptr_t>(stack) + size) & ~uintptr_t(15);
  asm volatile(
      "mov x9, sp\n"
      "mov sp, %0\n"
      "stp x9, x30, [sp, #-16]!\n"
      "blr %1\n"
      "ldp x9, x30, [sp], #16\n"
      "mov sp, x9\n"
      :
      : "r"(top), "r"(fn)
      : "x0", "x1", "x2", "x3", "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12",
        "x13", "x14", "x15", "x16", "x17", "x30", "v0", "v1", "v2", "v3", "v4", "v5", "v6",
        "v7", "v16", "v17", "v18", "v19", "v20", "v21", "v22", "v23", "v24", "v25", "v26",
        "v27", "v28", "v29", "v30", "v31", "cc", "memory");
  munmap(stack, size);
}
#else
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
void RunOnStack(size_t size, void (*fn)()) {
  void* stack = mmap(nullptr, size, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
  if (stack == MAP_FAILED) {
    std::fprintf(stderr, "platform::RunOnStack: cannot allocate a %zu byte stack\n", size);
    std::abort();
  }
  ucontext_t caller;
  getcontext(&g_stack_ctx);
  g_stack_ctx.uc_stack.ss_sp = stack;
  g_stack_ctx.uc_stack.ss_size = size;
  g_stack_ctx.uc_link = &caller;  // resume here on return
  makecontext(&g_stack_ctx, fn, 0);
  swapcontext(&caller, &g_stack_ctx);
  munmap(stack, size);
}
#pragma clang diagnostic pop
#endif

bool StartHostThread(size_t stack_size, void* (*fn)(void*), void* arg) {
  pthread_attr_t attr;
  pthread_attr_init(&attr);
  pthread_attr_setstacksize(&attr, stack_size);
  pthread_t th;
  const bool ok = pthread_create(&th, &attr, fn, arg) == 0;
  pthread_attr_destroy(&attr);
  if (!ok) return false;
  pthread_detach(th);
  return true;
}

ThreadRef CurrentThreadRef() { return ThreadRef(pthread_self()); }

bool InterruptThread(ThreadRef ref) {
  return pthread_kill(reinterpret_cast<pthread_t>(ref), SIGUSR2) == 0;
}

void ThreadName(char* buf, size_t size) {
  if (pthread_getname_np(pthread_self(), buf, size) != 0)
    std::snprintf(buf, size, "?");
}

void PrintHostBacktrace(FILE* out) {
  void* frames[64];
  const int nf = backtrace(frames, 64);
  backtrace_symbols_fd(frames, nf, fileno(out));
}

std::string UserDataDir() {
  if (const char* x = std::getenv("XDG_DATA_HOME"); x && *x)
    return std::string(x) + "/";
#if defined(__APPLE__)
  constexpr const char* kSuffix = "/Library/Application Support/";
#else
  constexpr const char* kSuffix = "/.local/share/";
#endif
  if (const char* h = std::getenv("HOME"); h && *h)
    return std::string(h) + kSuffix;
  return "/tmp/";
}

unsigned long ProcessId() { return static_cast<unsigned long>(getpid()); }

bool GmTime(time_t t, struct tm* out) { return gmtime_r(&t, out) != nullptr; }
bool LocalTime(time_t t, struct tm* out) { return localtime_r(&t, out) != nullptr; }
time_t TimeGm(struct tm* t) { return timegm(t); }
long LocalUtcOffsetSeconds(time_t t) {
  struct tm lt{};
  if (!localtime_r(&t, &lt)) return 0;
  return long(lt.tm_gmtoff);
}
std::string LocalTimeZoneName() {
  tzset();
  return tzname[0] ? tzname[0] : "UTC";
}

FaultContext ReadFaultContext(const void* uc) {
  FaultContext f;
  const auto* u = static_cast<const ucontext_t*>(uc);
#if defined(__linux__) && defined(__x86_64__)
  const greg_t* g = u->uc_mcontext.gregs;
  f.write_known = true;
  f.write = (g[REG_ERR] & 2) != 0;  // page-fault error code: W/R bit
  f.pc = uintptr_t(g[REG_RIP]);
  f.caller = *reinterpret_cast<const uintptr_t*>(g[REG_RSP]);
  f.fp = uintptr_t(g[REG_RBP]);
  f.sp = uintptr_t(g[REG_RSP]);
#elif defined(__APPLE__) && defined(__aarch64__)
  const auto& es = u->uc_mcontext->__es;
  const auto& ss = u->uc_mcontext->__ss;
  // ESR_EL1 of a data abort: ISS bit 6 is WnR (write, not read).
  f.write_known = true;
  f.write = (es.__esr >> 6) & 1;
  f.pc = uintptr_t(ss.__pc);
  f.caller = uintptr_t(ss.__lr);
  f.fp = uintptr_t(ss.__fp);
  f.sp = uintptr_t(ss.__sp);
#elif defined(__APPLE__) && defined(__x86_64__)
  const auto& es = u->uc_mcontext->__es;
  const auto& ss = u->uc_mcontext->__ss;
  f.write_known = true;
  f.write = (es.__err & 2) != 0;
  f.pc = uintptr_t(ss.__rip);
  f.caller = *reinterpret_cast<const uintptr_t*>(ss.__rsp);
  f.fp = uintptr_t(ss.__rbp);
  f.sp = uintptr_t(ss.__rsp);
#else
  (void)u;
#endif
  return f;
}

#if defined(__APPLE__)
namespace {
// Mach counts durations and deadlines in absolute-time units, and
// CLOCK_UPTIME_RAW is mach_absolute_time in nanoseconds.
uint64_t MachTicks(uint64_t ns) {
  static const mach_timebase_info_data_t tb = [] {
    mach_timebase_info_data_t i;
    mach_timebase_info(&i);
    return i;
  }();
  return uint64_t((unsigned __int128)ns * tb.denom / tb.numer);
}
}  // namespace

uint64_t MonotonicNs() { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }

void SleepUntilNs(uint64_t t) {
  auto ticks = MachTicks;
  // A timeshare thread's timer gets coalescing leeway: it woke 1-3.5 ms
  // late (no QoS class, latency tier or task role brought it under 1 ms).
  // A time-constraint (real-time) thread's timer has none and wakes
  // within some tens of microseconds. The thread is real-time only while
  // it waits: past its computation budget the kernel would demote it.
  const thread_act_t self = pthread_mach_thread_np(pthread_self());
  thread_time_constraint_policy_data_t rt = {};
  rt.computation = uint32_t(ticks(500000));  // 0.5 ms after waking
  rt.constraint = uint32_t(ticks(1000000));
  rt.preemptible = 1;
  const bool set = thread_policy_set(self, THREAD_TIME_CONSTRAINT_POLICY,
                                     reinterpret_cast<thread_policy_t>(&rt),
                                     THREAD_TIME_CONSTRAINT_POLICY_COUNT) == KERN_SUCCESS;
  while (MonotonicNs() < t) mach_wait_until(ticks(t));
  if (set) {
    thread_standard_policy_data_t ts = {};
    thread_policy_set(self, THREAD_STANDARD_POLICY, reinterpret_cast<thread_policy_t>(&ts),
                      THREAD_STANDARD_POLICY_COUNT);
  }
}
#else
namespace {
// The default slack (50 us) would delay every wake-up by about that.
void LowTimerSlack() {
  static thread_local bool set = false;
  if (!set) {
    prctl(PR_SET_TIMERSLACK, 1UL, 0UL, 0UL, 0UL);
    set = true;
  }
}
}  // namespace

uint64_t MonotonicNs() {
  timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return uint64_t(ts.tv_sec) * 1000000000u + uint64_t(ts.tv_nsec);
}

void SleepUntilNs(uint64_t t) {
  LowTimerSlack();
  timespec ts;
  ts.tv_sec = time_t(t / 1000000000u);
  ts.tv_nsec = long(t % 1000000000u);
  while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, nullptr) == EINTR) {
  }
}
#endif

void WaitUntilNs(uint64_t t) {
#if defined(__APPLE__)
  // The same absolute deadline as SleepUntilNs, without touching this
  // thread's scheduling policy: a thread that made itself real-time
  // (SetThreadRealTime) keeps that policy across the wait.
  while (MonotonicNs() < t) mach_wait_until(MachTicks(t));
#else
  LowTimerSlack();
  timespec ts;
  ts.tv_sec = time_t(t / 1000000000u);
  ts.tv_nsec = long(t % 1000000000u);
  while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, nullptr) == EINTR) {
  }
#endif
}

bool SetThreadRealTime(uint64_t period_ns, uint64_t computation_ns, uint64_t constraint_ns) {
#if defined(__APPLE__)
  // What a Core Audio render thread runs under: a time-constraint policy,
  // so the scheduler wakes it on its period whatever else the machine
  // does (a timeshare thread the game's threads can starve).
  const uint64_t constraint = constraint_ns < period_ns ? constraint_ns : period_ns;
  const uint64_t computation = computation_ns < constraint ? computation_ns : constraint;
  const thread_act_t self = pthread_mach_thread_np(pthread_self());
  thread_time_constraint_policy_data_t rt = {};
  rt.period = uint32_t(MachTicks(period_ns));
  rt.constraint = uint32_t(MachTicks(constraint));
  rt.computation = uint32_t(MachTicks(computation));
  rt.preemptible = 1;
  return thread_policy_set(self, THREAD_TIME_CONSTRAINT_POLICY,
                           reinterpret_cast<thread_policy_t>(&rt),
                           THREAD_TIME_CONSTRAINT_POLICY_COUNT) == KERN_SUCCESS;
#else
  // Linux wants CAP_SYS_NICE for SCHED_FIFO: the thread keeps whatever
  // class it was given and the caller falls back to the plain wait.
  (void)period_ns;
  (void)computation_ns;
  (void)constraint_ns;
  return false;
#endif
}

void SetThreadPriorityClass(int p) {
#if defined(__APPLE__)
  qos_class_t q = p >= 2 ? QOS_CLASS_USER_INTERACTIVE
                  : p >= 0 ? QOS_CLASS_USER_INITIATED
                           : QOS_CLASS_UTILITY;
  pthread_set_qos_class_self_np(q, 0);
#else
  if (p < 0) setpriority(PRIO_PROCESS, 0, p <= -2 ? 10 : 5);  // this thread (Linux)
#endif
}

void SetThreadName(const char* name) {
#if defined(__APPLE__)
  pthread_setname_np(name);
#else
  pthread_setname_np(pthread_self(), name);
#endif
}

void SetThreadQos(ThreadQos q) {
#if defined(__APPLE__)
  const qos_class_t c = q.cls == ThreadQos::kUserInteractive ? QOS_CLASS_USER_INTERACTIVE
                        : q.cls == ThreadQos::kUserInitiated ? QOS_CLASS_USER_INITIATED
                                                             : QOS_CLASS_UTILITY;
  const int rel = q.relative > 0 ? 0 : q.relative < QOS_MIN_RELATIVE_PRIORITY
                                           ? QOS_MIN_RELATIVE_PRIORITY
                                           : q.relative;
  pthread_set_qos_class_self_np(c, rel);
#else
  if (q.cls == ThreadQos::kUtility) setpriority(PRIO_PROCESS, 0, 5);  // this thread (Linux)
#endif
}

const char* ThreadQosName() {
#if defined(__APPLE__)
  qos_class_t c = QOS_CLASS_UNSPECIFIED;
  int rel = 0;
  pthread_get_qos_class_np(pthread_self(), &c, &rel);
  const char* name;
  switch (c) {
    case QOS_CLASS_USER_INTERACTIVE: name = "user-interactive"; break;
    case QOS_CLASS_USER_INITIATED: name = "user-initiated"; break;
    case QOS_CLASS_DEFAULT: name = "default"; break;
    case QOS_CLASS_UTILITY: name = "utility"; break;
    case QOS_CLASS_BACKGROUND: name = "background"; break;
    default: name = "unspecified"; break;
  }
  if (!rel) return name;
  static thread_local char buf[32];
  std::snprintf(buf, sizeof buf, "%s %d", name, rel);
  return buf;
#else
  return "n/a";
#endif
}

bool RedirectToCall(void* uc, void (*fn)()) {
#if defined(__APPLE__) && defined(__aarch64__)
  auto& ss = static_cast<ucontext_t*>(uc)->uc_mcontext->__ss;
  // The unwinder looks up a return address minus one, which lands inside
  // the faulting instruction (arm64 instructions are 4 bytes).
  ss.__lr = ss.__pc + 4;
  ss.__pc = reinterpret_cast<uint64_t>(fn);
  return true;
#else
  (void)uc;
  (void)fn;
  return false;
#endif
}

#endif  // _WIN32

}  // namespace recomp::platform
