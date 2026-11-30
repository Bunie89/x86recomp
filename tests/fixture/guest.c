// 32-bit guest fixture for the Windows host runtime: checks the 16-bit
// PUSHF/POPF forms and KUSER_SHARED_DATA, then calls ExitThread(42) through
// its kernel32 import. Built with -nostdlib; the entry point is `entry`
// (PE symbol _entry).

__declspec(dllimport) __attribute__((noreturn)) void __stdcall ExitThread(unsigned long code);

// 66 9C / 66 9D: the word forms. A word push moves ESP by two and snapshots
// DF from c.eflags, which CLD/STD update; a word pop writes only the low 16
// EFLAGS bits, so a following word push reports the popped DF.
static __inline__ __attribute__((always_inline)) int WordPushSeesDf(void) {
  unsigned short f;
  __asm__ __volatile__("std\n\tpushfw\n\tpopw %0\n\tcld"
                       : "=r"(f) :: "cc", "memory");
  return (f & 0x400u) != 0;
}

static __inline__ __attribute__((always_inline)) int WordPushSize(void) {
  unsigned before, after;
  __asm__ __volatile__("movl %%esp, %0\n\tpushfw\n\tmovl %%esp, %1\n\tpopfw"
                       : "=r"(before), "=r"(after) :: "cc", "memory");
  return before - after == 2;
}

static __inline__ __attribute__((always_inline)) int WordPopRestoresDf(void) {
  unsigned short in = 0x602u, f;
  __asm__ __volatile__("pushw %1\n\tpopfw\n\tpushfw\n\tpopw %0\n\tcld"
                       : "=r"(f) : "r"(in) : "cc", "memory");
  return f == 0x602u;
}

__declspec(noreturn) void entry(void) {
  if (!WordPushSeesDf() || !WordPushSize() || !WordPopRestoresDf()) ExitThread(43);
  if (*(volatile unsigned*)0x7FFE0008u != 0x12345678u) ExitThread(44);
  if (*(volatile unsigned*)0x7FFE0014u != 0x12345678u) ExitThread(45);
  ExitThread(42);
}
