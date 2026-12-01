// 32-bit guest fixture: CreateFile/ReadFile must expose a binary byte
// stream. Write A CRLF B, then check that seek-to-end reports four bytes and
// ReadFile returns all four bytes unchanged. Windows CRT text mode would
// expand the LF on write and strip the CR on read, so this catches both
// halves of the regression through the same guest HLE path Fable uses.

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
__declspec(dllimport) DWORD __stdcall SetFilePointer(HANDLE file, DWORD distance,
                                                     DWORD* high, DWORD method);
__declspec(dllimport) int __stdcall DeleteFileA(const char* path);
__declspec(dllimport) DWORD __stdcall GetPrivateProfileStringA(
    const char* section, const char* key, const char* fallback, char* destination,
    DWORD capacity, const char* path);
__declspec(dllimport) int __stdcall WritePrivateProfileStringA(
    const char* section, const char* key, const char* value, const char* path);
__declspec(dllimport) DWORD __stdcall GetLastError(void);
__declspec(dllimport) int __stdcall LockFile(HANDLE, DWORD, DWORD, DWORD, DWORD);
__declspec(dllimport) int __stdcall UnlockFile(HANDLE, DWORD, DWORD, DWORD, DWORD);
typedef struct { DWORD internal, internal_high, offset, offset_high; HANDLE event; } OVERLAPPED;
__declspec(dllimport) int __stdcall LockFileEx(HANDLE, DWORD, DWORD, DWORD, DWORD, OVERLAPPED*);
__declspec(dllimport) int __stdcall UnlockFileEx(HANDLE, DWORD, DWORD, DWORD, OVERLAPPED*);
__declspec(dllimport) int __stdcall DuplicateHandle(HANDLE, HANDLE, HANDLE, HANDLE*, DWORD, int, DWORD);
__declspec(dllimport) __attribute__((noreturn)) void __stdcall ExitThread(DWORD code);

#define INVALID_HANDLE ((HANDLE)0xFFFFFFFFu)
#define GENERIC_READ_WRITE 0xC0000000u
#define GENERIC_READ 0x80000000u
#define CREATE_ALWAYS 2u
#define OPEN_EXISTING 3u
#define FILE_BEGIN 0u
#define FILE_END 2u

static char g_path[] = "C:\\fixture-crlf.bin";
static char g_buffer[4];
static DWORD g_count;
static char g_profile_path[] = "C:\\fixture-profile.ini";
static char g_profile_value[16];

__attribute__((always_inline)) static inline void check_profile(void) {
  static const char profile[] = "[Game]\r\n Mode = \"second\" \t\r\nBlank= \r\n";
  HANDLE file = CreateFileA(g_profile_path, GENERIC_READ_WRITE, 0, 0, CREATE_ALWAYS, 0x80, 0);
  if (file == INVALID_HANDLE) ExitThread(11);
  if (!WriteFile(file, profile, sizeof profile - 1, &g_count, 0) ||
      g_count != sizeof profile - 1 || !CloseHandle(file)) ExitThread(12);

  if (GetPrivateProfileStringA("game", "MODE", "bad", g_profile_value, sizeof g_profile_value,
                               g_profile_path) != 6 || GetLastError() != 0)
    ExitThread(13);
  static const char expected[] = "second";
  for (unsigned i = 0; i < sizeof expected; ++i)
    if (g_profile_value[i] != expected[i]) ExitThread(14);

  if (GetPrivateProfileStringA("GAME", "mode", "bad", g_profile_value, 4, g_profile_path) != 3 ||
      GetLastError() != 234 || g_profile_value[2] != 'c' || g_profile_value[3] != '\0')
    ExitThread(15);
  if (GetPrivateProfileStringA("Game", "blank", "bad", g_profile_value,
                               sizeof g_profile_value, g_profile_path) != 0 ||
      GetLastError() != 0 || g_profile_value[0] != '\0')
    ExitThread(16);

  if (!DeleteFileA(g_profile_path)) ExitThread(17);
  if (GetPrivateProfileStringA("Game", "Mode", "on  ", g_profile_value,
                               sizeof g_profile_value, g_profile_path) != 2 ||
      GetLastError() != 2 || g_profile_value[0] != 'o' ||
      g_profile_value[1] != 'n' || g_profile_value[2] != '\0')
    ExitThread(18);

  // A global flush (every name null) succeeds; a named refresh of a file
  // with no profile mapping reports that the file is missing.
  if (!WritePrivateProfileStringA(0, 0, 0, 0)) ExitThread(19);
  if (WritePrivateProfileStringA(0, 0, 0, g_profile_path) != 0 ||
      GetLastError() != 2)
    ExitThread(20);
}

__attribute__((always_inline)) static inline void check_locks(void) {
  HANDLE a = CreateFileA(g_path, GENERIC_READ_WRITE, 3, 0, OPEN_EXISTING, 0x80, 0);
  HANDLE b = CreateFileA(g_path, GENERIC_READ_WRITE, 3, 0, OPEN_EXISTING, 0x80, 0);
  if (a == INVALID_HANDLE || b == INVALID_HANDLE) ExitThread(21);
  if (!LockFile(a, 1, 0, 2, 0) || LockFile(b, 2, 0, 1, 0) ||
      GetLastError() != 33) ExitThread(22);
  if (SetFilePointer(b, 1, 0, FILE_BEGIN) != 1 ||
      ReadFile(b, g_buffer, 1, &g_count, 0) || GetLastError() != 33 || g_count)
    ExitThread(23);
  if (SetFilePointer(a, 1, 0, FILE_BEGIN) != 1 ||
      !ReadFile(a, g_buffer, 1, &g_count, 0) || g_count != 1 || g_buffer[0] != '\r')
    ExitThread(24);
  if (SetFilePointer(b, 3, 0, FILE_BEGIN) != 3 ||
      !ReadFile(b, g_buffer, 1, &g_count, 0) || g_count != 1 || g_buffer[0] != 'B')
    ExitThread(25);
  if (UnlockFile(b, 1, 0, 2, 0) || GetLastError() != 158 ||
      !UnlockFile(a, 1, 0, 2, 0)) ExitThread(26);
  OVERLAPPED ov = {0};
  ov.offset = 1;
  if (!LockFileEx(a, 1, 0, 2, 0, &ov) || !LockFileEx(b, 1, 0, 2, 0, &ov))
    ExitThread(27);
  if (SetFilePointer(a, 1, 0, FILE_BEGIN) != 1 ||
      WriteFile(a, "X", 1, &g_count, 0) || GetLastError() != 33 ||
      !UnlockFileEx(a, 0, 2, 0, &ov) || !UnlockFileEx(b, 0, 2, 0, &ov))
    ExitThread(28);
  // A duplicate shares its open file object, including its locks.
  HANDLE dup = 0;
  if (!LockFile(a, 1, 0, 2, 0) ||
      !DuplicateHandle((HANDLE)-1, a, (HANDLE)-1, &dup, 0, 0, 2) ||
      !CloseHandle(a) || LockFile(b, 1, 0, 2, 0) || GetLastError() != 33)
    ExitThread(29);
  if (!CloseHandle(dup) || !LockFile(b, 1, 0, 2, 0) ||
      !UnlockFile(b, 1, 0, 2, 0) ||
      // Windows accepts a zero-length lock and its exact unlock.
      !LockFile(b, 64, 0, 0, 0) || !UnlockFile(b, 64, 0, 0, 0) ||
      !CloseHandle(b)) ExitThread(30);
}

__declspec(noreturn) void entry(void) {
  HANDLE file = CreateFileA(g_path, GENERIC_READ_WRITE, 0, 0, CREATE_ALWAYS, 0x80, 0);
  if (file == INVALID_HANDLE) ExitThread(1);

  const char data[4] = {'A', '\r', '\n', 'B'};
  if (!WriteFile(file, data, 4, &g_count, 0) || g_count != 4) ExitThread(2);
  if (!CloseHandle(file)) ExitThread(3);

  file = CreateFileA(g_path, GENERIC_READ, 0, 0, OPEN_EXISTING, 0x80, 0);
  if (file == INVALID_HANDLE) ExitThread(4);
  if (SetFilePointer(file, 0, 0, FILE_END) != 4) ExitThread(5);
  if (SetFilePointer(file, 0, 0, FILE_BEGIN) != 0) ExitThread(6);
  if (!ReadFile(file, g_buffer, 4, &g_count, 0) || g_count != 4) ExitThread(7);
  if (g_buffer[0] != 'A' || g_buffer[1] != '\r' ||
      g_buffer[2] != '\n' || g_buffer[3] != 'B') ExitThread(8);
  if (!CloseHandle(file)) ExitThread(9);
  check_locks();
  if (!DeleteFileA(g_path)) ExitThread(10);
  check_profile();
  ExitThread(42);
}
