// 32-bit guest fixture for the Windows host runtime: calls ExitThread(42)
// through its kernel32 import. Built with -nostdlib; the entry point is
// `entry` (PE symbol _entry).

__declspec(dllimport) __attribute__((noreturn)) void __stdcall ExitThread(unsigned long code);

__declspec(noreturn) void entry(void) {
  ExitThread(42);
}
