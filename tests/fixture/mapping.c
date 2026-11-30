// 32-bit guest fixture: file and file-mapping HLE. Creates a file, maps a
// writable view, edits it, unmaps (write-back), then reopens and verifies
// the edit. Also opens a pagefile mapping the host launcher seeded by name
// (GameConfig::shared_memory) and checks its bytes. Built with -nostdlib;
// the entry point is `entry`.

typedef unsigned long DWORD;
typedef void* HANDLE;

__declspec(dllimport) HANDLE __stdcall CreateFileA(const char* path, DWORD access,
                                                    DWORD share, void* security,
                                                    DWORD disposition, DWORD flags,
                                                    HANDLE template_file);
__declspec(dllimport) int __stdcall WriteFile(HANDLE file, const void* buf, DWORD n,
                                              DWORD* written, void* overlapped);
__declspec(dllimport) int __stdcall ReadFile(HANDLE file, void* buf, DWORD n,
                                             DWORD* read, void* overlapped);
__declspec(dllimport) int __stdcall CloseHandle(HANDLE h);
__declspec(dllimport) HANDLE __stdcall CreateFileMappingA(HANDLE file, void* security,
                                                           DWORD protect, DWORD size_hi,
                                                           DWORD size_lo,
                                                           const char* name);
__declspec(dllimport) HANDLE __stdcall OpenFileMappingA(DWORD access, int inherit,
                                                        const char* name);
__declspec(dllimport) void* __stdcall MapViewOfFile(HANDLE mapping, DWORD access,
                                                     DWORD offset_hi, DWORD offset_lo,
                                                     DWORD size);
__declspec(dllimport) int __stdcall UnmapViewOfFile(const void* base);
__declspec(dllimport) int __stdcall DeleteFileA(const char* path);
__declspec(dllimport) __attribute__((noreturn)) void __stdcall ExitThread(DWORD code);

#define INVALID_HANDLE ((HANDLE)0xFFFFFFFFu)
#define GENERIC_READ_WRITE 0xC0000000u
#define CREATE_ALWAYS 2u
#define OPEN_EXISTING 3u
#define PAGE_READWRITE 4u
#define FILE_MAP_WRITE 2u
#define FILE_MAP_READ 4u

static char g_path[] = "C:\\fixture-map.bin";
static char g_shared_name[] = "-=[fixture-shared]=-";
static char g_buffer[8];
static DWORD g_count;

static int Check(const char* expect) {
  for (int i = 0; i < 4; i++)
    if (g_buffer[i] != expect[i]) return 0;
  return g_count == 4;
}

__declspec(noreturn) void entry(void) {
  HANDLE file = CreateFileA(g_path, GENERIC_READ_WRITE, 0, 0, CREATE_ALWAYS, 0x80, 0);
  if (file == INVALID_HANDLE) ExitThread(1);

  const char data[4] = {'A', 'B', 'C', 'D'};
  if (!WriteFile(file, data, 4, &g_count, 0) || g_count != 4) ExitThread(2);

  HANDLE mapping = CreateFileMappingA(file, 0, PAGE_READWRITE, 0, 4, 0);
  if (!mapping) ExitThread(3);
  char* view = (char*)MapViewOfFile(mapping, FILE_MAP_WRITE, 0, 0, 4);
  if (!view) ExitThread(4);
  if (view[0] != 'A' || view[1] != 'B' || view[2] != 'C' || view[3] != 'D')
    ExitThread(5);
  view[0] = 'Z';
  if (!UnmapViewOfFile(view)) ExitThread(6);
  if (!CloseHandle(mapping)) ExitThread(7);
  if (!CloseHandle(file)) ExitThread(8);

  file = CreateFileA(g_path, 0x80000000u, 0, 0, OPEN_EXISTING, 0x80, 0);
  if (file == INVALID_HANDLE) ExitThread(9);
  if (!ReadFile(file, g_buffer, 4, &g_count, 0)) ExitThread(10);
  if (!Check("ZBCD")) ExitThread(11);
  if (!CloseHandle(file)) ExitThread(12);
  if (!DeleteFileA(g_path)) ExitThread(13);

  HANDLE shared = OpenFileMappingA(FILE_MAP_READ, 0, g_shared_name);
  if (!shared) ExitThread(14);
  char* shared_view = (char*)MapViewOfFile(shared, FILE_MAP_READ, 0, 0, 4);
  if (!shared_view) ExitThread(15);
  if (shared_view[0] != 'S' || shared_view[1] != 'E' ||
      shared_view[2] != 'E' || shared_view[3] != 'D')
    ExitThread(16);
  if (!UnmapViewOfFile(shared_view)) ExitThread(17);
  if (!CloseHandle(shared)) ExitThread(18);

  ExitThread(42);
}
