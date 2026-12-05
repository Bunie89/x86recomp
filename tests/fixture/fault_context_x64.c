__declspec(dllimport) __declspec(noreturn) void ExitProcess(unsigned code);

void entry(void) {
  // The diagnostic must retain the high bits of this unallocated VA.
  ExitProcess(*(volatile unsigned*)0x180000000ULL);
}
