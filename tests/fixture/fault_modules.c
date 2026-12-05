#include <windows.h>

typedef struct Registration {
  struct Registration* next;
  int (__stdcall* handler)(const EXCEPTION_RECORD*, void*, const CONTEXT*, void*);
} Registration;

static volatile unsigned* page;
static unsigned (*read_page)(const volatile unsigned*);
static volatile unsigned faults;

static int __stdcall HandleFault(const EXCEPTION_RECORD* record, void* frame,
                                 const CONTEXT* context, void* dispatcher) {
  (void)frame;
  (void)dispatcher;
  DWORD offset = context->Eip - (DWORD)read_page;
  if (record->ExceptionCode != EXCEPTION_ACCESS_VIOLATION ||
      record->ExceptionAddress != (void*)context->Eip || offset >= 32 ||
      record->ExceptionInformation[1] != (DWORD)page)
    ExitThread(3);
  if (!VirtualAlloc((void*)page, 4096, MEM_COMMIT, PAGE_READWRITE)) ExitThread(4);
  *page = 0x12345678;
  ++faults;
  return ExceptionContinueExecution;
}

void entry(void) {
  HMODULE dll = LoadLibraryA("fault_module.dll");
  if (!dll) ExitThread(1);
  read_page = (unsigned (*)(const volatile unsigned*))GetProcAddress(dll, "ReadPage");
  if (!read_page) ExitThread(2);
  page = VirtualAlloc((void*)0x36000000u, 4096, MEM_RESERVE, PAGE_NOACCESS);
  if (!page) ExitThread(5);
  Registration reg;
  __asm__ volatile("movl %%fs:0, %0" : "=r"(reg.next));
  reg.handler = HandleFault;
  __asm__ volatile("movl %0, %%fs:0" : : "r"(&reg) : "memory");
  const unsigned value = read_page(page);
  __asm__ volatile("movl %0, %%fs:0" : : "r"(reg.next) : "memory");
  ExitThread(value == 0x12345678 && faults == 1 ? 42 : 6);
}
