// 32-bit guest fixture: CreateThread/WaitForSingleObject. The lifted entry
// is also the thread routine: the first invocation starts the thread, the
// second (after `started` is set) records that it ran and exits. The main
// invocation waits and reports 42 when the guest flag changed.

typedef unsigned long DWORD;
typedef void* HANDLE;

__declspec(dllimport) HANDLE __stdcall CreateThread(void* attributes, DWORD stack_size,
                                                     DWORD(__stdcall* start)(void*),
                                                     void* arg, DWORD flags, DWORD* tid);
__declspec(dllimport) DWORD __stdcall WaitForSingleObject(HANDLE h, DWORD ms);
__declspec(dllimport) __attribute__((noreturn)) void __stdcall ExitThread(DWORD code);
__declspec(dllimport) long __stdcall InterlockedExchangeAdd(volatile long* value, long addend);
__declspec(dllimport) long __stdcall InterlockedCompareExchange(volatile long* value,
                                                               long replacement,
                                                               long expected);

static volatile DWORD g_started;
static volatile DWORD g_ran;
static volatile long g_total = 9;

__declspec(noreturn) void entry(void) {
  if (g_started) {
    if (InterlockedExchangeAdd(&g_total, -4) != 16) ExitThread(4);
    g_ran = 1;
    ExitThread(43);
  }
  g_started = 1;
  if (InterlockedExchangeAdd(&g_total, 7) != 9) ExitThread(5);
  DWORD tid = 0;
  HANDLE h = CreateThread(0, 0, (DWORD(__stdcall*)(void*))entry, 0, 0, &tid);
  if (!h) ExitThread(1);
  if (WaitForSingleObject(h, 0xFFFFFFFF) != 0) ExitThread(2);  // WAIT_OBJECT_0
  if (g_ran != 1 || g_total != 12) ExitThread(3);
  if (InterlockedCompareExchange(&g_total, 20, 11) != 12 || g_total != 12) ExitThread(6);
  if (InterlockedCompareExchange(&g_total, 20, 12) != 12 || g_total != 20) ExitThread(7);
  ExitThread(42);
}
