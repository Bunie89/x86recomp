// 32-bit guest fixture: an access violation must reach the guest SEH chain
// with the exact faulting instruction and stack. The handler commits the
// reserved page and returns ExceptionContinueExecution, so the faulting
// load retries and completes.
//
// The context offsets are the 32-bit Windows CONTEXT layout:
//   Ebp +0xB4, Eip +0xB8, Esp +0xC4
// and EXCEPTION_RECORD.ExceptionAddress is +0x0C.

typedef unsigned long DWORD;
typedef void* PVOID;

__declspec(dllimport) PVOID __stdcall VirtualAlloc(PVOID addr, DWORD size,
                                                   DWORD type, DWORD prot);
__declspec(dllimport) DWORD __stdcall VirtualFree(PVOID addr, DWORD size, DWORD type);
__declspec(dllimport) __attribute__((noreturn)) void __stdcall ExitThread(DWORD code);
__declspec(dllimport) int __stdcall EnumSystemLocalesA(int (__stdcall*)(char*), DWORD);
__declspec(dllimport) DWORD __stdcall GetLastError(void);
__declspec(dllimport) void __stdcall SetLastError(DWORD);

#define MEM_COMMIT 0x1000
#define MEM_RESERVE 0x2000
#define MEM_RELEASE 0x8000
#define PAGE_NOACCESS 0x01
#define PAGE_READWRITE 0x04

typedef struct Registration {
  struct Registration* next;
  int(__stdcall* handler)(void*, void*, void*, void*);
} Registration;

static volatile DWORD g_page;
static volatile DWORD g_expected_esp;
static volatile DWORD g_expected_ebp;
static volatile DWORD g_fault_pc;
static volatile DWORD g_fault_esp;
static volatile DWORD g_fault_ebp;
static volatile DWORD g_fault_eax;
static volatile DWORD g_fault_ecx;
static volatile DWORD g_fault_edx;
static volatile DWORD g_fault_ebx;
static volatile DWORD g_fault_esi;
static volatile DWORD g_fault_edi;
static volatile DWORD g_value;
static volatile DWORD g_saved_esp;
static volatile DWORD g_outer_page, g_inner_page;
static volatile DWORD g_outer_count, g_inner_count;
static volatile DWORD g_after_hle;

static DWORD Read32(const void* p, unsigned off) {
  return *(const volatile DWORD*)((const char*)p + off);
}

static int __stdcall FaultHandler(void* rec, void* frame, void* ctx, void* dc) {
  (void)frame;
  (void)dc;
  g_fault_pc = Read32(rec, 0x0C);
  g_fault_esp = Read32(ctx, 0xC4);
  g_fault_ebp = Read32(ctx, 0xB4);
  g_fault_eax = Read32(ctx, 0xB0);
  g_fault_ecx = Read32(ctx, 0xAC);
  g_fault_edx = Read32(ctx, 0xA8);
  g_fault_ebx = Read32(ctx, 0xA4);
  g_fault_esi = Read32(ctx, 0xA0);
  g_fault_edi = Read32(ctx, 0x9C);
  // The exception record and the context must name the same instruction.
  if (Read32(ctx, 0xB8) != g_fault_pc) ExitThread(11);
  if (!VirtualAlloc((PVOID)g_page, 0x1000, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE))
    ExitThread(12);
  return 0;  // ExceptionContinueExecution: retry the load
}

static void FaultOnce(void) {
  // Set every GP register to a marker, then fault on the page through EDI.
  // The fault context must report these pre-instruction values, not the
  // last spill.
  __asm__ __volatile__(
      "movl $0x11111111, %%eax\n\t"
      "movl $0x22222222, %%ecx\n\t"
      "movl $0x33333333, %%edx\n\t"
      "movl $0x44444444, %%ebx\n\t"
      "movl $0x66666666, %%esi\n\t"
      "movl %3, %%edi\n\t"
      "movl %%esp, %0\n\t"
      "movl %%ebp, %1\n\t"
      "movl (%%edi), %%eax\n\t"
      "movl %%eax, %2\n\t"
      : "=m"(g_expected_esp), "=m"(g_expected_ebp), "=m"(g_value)
      : "m"(g_page)
      : "eax", "ecx", "edx", "ebx", "esi", "edi", "memory");
}

static void PushFault(void) {
  // Move ESP into the released page and push: the faulting store must
  // report the decremented ESP, not the value ESP had on entry.
  __asm__ __volatile__(
      "movl %%esp, %0\n\t"
      "movl %1, %%esp\n\t"
      "addl $0x800, %%esp\n\t"
      "pushl $0x55555555\n\t"
      "movl %0, %%esp\n\t"
      : "=m"(g_saved_esp)
      : "m"(g_page)
      : "memory");
}

static DWORD ReleasedPage(void) {
  PVOID page = VirtualAlloc(0, 0x1000, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
  if (!page || !VirtualFree(page, 0, MEM_RELEASE)) ExitThread(20);
  return (DWORD)page;
}

static int __stdcall NestedHandler(void* rec, void* frame, void* ctx, void* dc) {
  (void)frame;
  (void)dc;
  DWORD addr = Read32(rec, 0x18);
  if (Read32(ctx, 0xB8) != Read32(rec, 0x0C)) ExitThread(21);
  if (addr == g_outer_page) {
    if (Read32(ctx, 0xB0) != 0x71234567 || (Read32(ctx, 0xC0) & 0x8D5) != 0x45)
      ExitThread(22);
    if (g_after_hle && Read32(ctx, 0xB4) != 0) ExitThread(29);
    if (++g_outer_count == 1) {
      g_value = *(volatile DWORD*)g_inner_page;
      // Leave the outer page inaccessible. The same host load retries,
      // without re-running the snapshot that preceded it.
      return 0;
    }
  } else if (addr == g_inner_page) {
    ++g_inner_count;
  } else {
    ExitThread(23);
  }
  if (!VirtualAlloc((PVOID)addr, 0x1000, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE))
    ExitThread(24);
  return 0;
}

static __attribute__((naked, noinline, used)) void EntryFault(void) {
  __asm__ __volatile__(
      "movl _g_outer_page, %edx\n\t"
      "movl (%edx), %edx\n\t"
      "ret\n\t");
}

static int __attribute__((naked)) __stdcall LocaleCallback(char* locale) {
  __asm__ __volatile__(
      "movl $0x71234567, %eax\n\t"
      "cmpl %eax, %eax\n\t"
      "stc\n\t"
      "call _EntryFault\n\t"
      "movl $0, %eax\n\t"
      "ret $4\n\t");
}

static __attribute__((naked, noinline, used)) void AfterHleFault(void) {
  __asm__ __volatile__(
      "pushl %ebp\n\t"
      "movl $0, %ebp\n\t"
      "cmpl %eax, %eax\n\t"
      "stc\n\t"
      "call *__imp__GetLastError@0\n\t"
      "jnc 1f\n\t"
      "movl $0x55556666, %ecx\n\t"
      "1: movl _g_outer_page, %edx\n\t"
      "movl (%edx), %edx\n\t"
      "popl %ebp\n\t"
      "ret\n\t");
}

static __attribute__((noinline)) void TestNestedAndCallback(void) {
  g_outer_page = ReleasedPage();
  // Keep the two inaccessible addresses distinct.
  if (!VirtualAlloc((PVOID)g_outer_page, 0x1000, MEM_RESERVE, PAGE_NOACCESS))
    ExitThread(25);
  g_inner_page = ReleasedPage();
  if (!VirtualFree((PVOID)g_outer_page, 0, MEM_RELEASE)) ExitThread(26);

  Registration reg;
  __asm__ __volatile__("movl %%fs:0, %0" : "=r"(reg.next));
  reg.handler = NestedHandler;
  __asm__ __volatile__("movl %0, %%fs:0" : : "r"(&reg) : "memory");
  if (!EnumSystemLocalesA(LocaleCallback, 1)) ExitThread(27);
  if (g_outer_count != 2 || g_inner_count != 1) ExitThread(28);
  if (!VirtualFree((PVOID)g_outer_page, 0, MEM_RELEASE)) ExitThread(30);
  g_after_hle = 1;
  SetLastError(0x71234567);
  AfterHleFault();
  __asm__ __volatile__("movl %0, %%fs:0" : : "r"(reg.next) : "memory");
  if (g_outer_count != 3 || g_inner_count != 1) ExitThread(31);
}

static __attribute__((noinline)) void TestMemoryHints(void) {
  // None of these operands (including the encoded memory NOP) is read.
  __asm__ __volatile__(
      "leal 0x4(%%eax), %%edx\n\t"
      "nopl 0x8(%%eax)\n\t"
      "prefetchnta (%%eax)\n\t"
      "prefetcht0 (%%eax)\n\t"
      "prefetcht1 (%%eax)\n\t"
      "prefetcht2 (%%eax)\n\t"
      "prefetchw (%%eax)\n\t"
      : : "a"(0) : "edx");
}

__declspec(noreturn) void entry(void) {
  // Reserve and commit a page, then release the whole reservation: the
  // load must fault, and the handler reserves and commits it again. This
  // does not depend on which address the allocator hands out.
  PVOID page = VirtualAlloc(0, 0x1000, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
  if (!page) ExitThread(1);
  if (!VirtualFree(page, 0, MEM_RELEASE)) ExitThread(6);
  g_page = (DWORD)page;
  // The runtime's SEH walk requires the registration record to live on
  // this thread's guest stack, as Windows' own records do.
  Registration reg;
  void* prev;
  __asm__ __volatile__("movl %%fs:0, %0" : "=r"(prev));
  reg.next = (Registration*)prev;
  reg.handler = FaultHandler;
  __asm__ __volatile__("movl %0, %%fs:0" ::"r"(&reg) : "memory");
  FaultOnce();
  __asm__ __volatile__("movl %0, %%fs:0" ::"r"(reg.next) : "memory");

  if (!g_fault_pc) ExitThread(2);
  // The handler must have seen the instruction in this function, not the
  // last spill (which would be zero or a call site).
  DWORD e = (DWORD)(void*)entry;
  if (g_fault_pc < e || g_fault_pc >= e + 0x200) ExitThread(3);
  if (g_fault_esp != g_expected_esp) ExitThread(4);
  if (g_fault_ebp != g_expected_ebp) ExitThread(5);
  if (g_fault_eax != 0x11111111) ExitThread(7);
  if (g_fault_ecx != 0x22222222) ExitThread(8);
  if (g_fault_edx != 0x33333333) ExitThread(9);
  if (g_fault_ebx != 0x44444444) ExitThread(10);
  if (g_fault_esi != 0x66666666) ExitThread(13);
  if (g_fault_edi != g_page) ExitThread(14);
  const DWORD first_pc = g_fault_pc;

  // Second fault: a push into the released page. The handler commits it
  // and the retry writes the value; the context ESP must be the decremented
  // one. A second registration record lives on the stack too.
  if (!VirtualFree(page, 0, MEM_RELEASE)) ExitThread(15);
  Registration reg2;
  void* prev2;
  __asm__ __volatile__("movl %%fs:0, %0" : "=r"(prev2));
  reg2.next = (Registration*)prev2;
  reg2.handler = FaultHandler;
  __asm__ __volatile__("movl %0, %%fs:0" ::"r"(&reg2) : "memory");
  PushFault();
  __asm__ __volatile__("movl %0, %%fs:0" ::"r"(reg2.next) : "memory");
  if (g_fault_pc == first_pc) ExitThread(18);
  DWORD p = (DWORD)(void*)PushFault;
  if (!((g_fault_pc >= e && g_fault_pc < e + 0x400) ||
        (g_fault_pc >= p && g_fault_pc < p + 0x80)))
    ExitThread(16);
  if (g_fault_esp != g_page + 0x7FC) ExitThread(17);
  TestMemoryHints();
  TestNestedAndCallback();
  ExitThread(42);
}
