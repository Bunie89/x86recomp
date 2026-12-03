// Exercise a Unicode window class, including ANSI CreateWindowEx callers.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

static const WCHAR kClass[] = L"WindowFixture\u00C9";
static const WCHAR kTitle[] = L"\u72AC\u7ADC";
static WNDCLASSEXW g_wc;
static unsigned g_creation_messages;
static HWND g_enum_window;
static unsigned g_enum_count;

static BOOL CALLBACK __attribute__((section(".enumproc")))
EnumProc(HWND hwnd, LPARAM lp) {
  (void)lp;
  if (hwnd == g_enum_window) ++g_enum_count;
  return TRUE;
}

static LRESULT CALLBACK __attribute__((section(".wndproc")))
WindowProc(HWND hwnd, UINT message, WPARAM wp, LPARAM lp) {
  if (message == WM_NCCREATE || message == WM_CREATE) {
    const CREATESTRUCTW* info = (const CREATESTRUCTW*)lp;
    const WCHAR* title = info->lpszName;
    const BOOL ansi_caller = info->lpCreateParams == (void*)2;
    if (ansi_caller) {
      if (title[0] != L'A' || title[1] != L'n' || title[2] != 0)
        ExitProcess(11);
    } else if (title[0] != kTitle[0] || title[1] != kTitle[1] || title[2] != 0) {
      ExitProcess(12);
    }
    ++g_creation_messages;
  }
  return DefWindowProcW(hwnd, message, wp, lp);
}

void entry(void) {
  HINSTANCE instance = GetModuleHandleA(0);
  g_wc.cbSize = sizeof(g_wc);
  g_wc.lpfnWndProc = WindowProc;
  g_wc.hInstance = instance;
  g_wc.lpszClassName = kClass;
  ATOM atom = RegisterClassExW(&g_wc);
  if (!atom) ExitProcess(1);

  HWND window = CreateWindowExW(0, kClass, kTitle, 0, 0, 0, 160, 120, 0, 0, instance, (void*)1);
  if (!window || g_creation_messages != 2) ExitProcess(2);
  DWORD owner_process = 0;
  DWORD owner_thread = GetWindowThreadProcessId(window, &owner_process);
  if (owner_thread != GetCurrentThreadId() ||
      owner_process != GetCurrentProcessId() ||
      GetWindowThreadProcessId(window, 0) != owner_thread)
    ExitProcess(13);
  if (GetWindowThreadProcessId(0, &owner_process) != 0 ||
      GetLastError() != ERROR_INVALID_WINDOW_HANDLE ||
      owner_process != GetCurrentProcessId())
    ExitProcess(14);
  if (AttachThreadInput(owner_thread, owner_thread, TRUE) ||
      GetLastError() != ERROR_INVALID_PARAMETER)
    ExitProcess(15);
  if (AttachThreadInput(owner_thread, owner_thread, FALSE) ||
      GetLastError() != ERROR_INVALID_PARAMETER)
    ExitProcess(16);
  if (FindWindowW(kClass, kTitle) != window) ExitProcess(3);
  WCHAR class_w[32];
  if (GetClassNameW(window, class_w, 32) != 14) ExitProcess(17);
  for (int i = 0; i < 15; i++)
    if (class_w[i] != kClass[i]) ExitProcess(17);
  char class_a[32];
  if (GetClassNameA(window, class_a, 32) != 14) ExitProcess(18);
  if (class_a[13] != (char)0xC9 || class_a[14] != 0) ExitProcess(18);
  for (int i = 0; i < 13; i++)
    if (class_a[i] != "WindowFixture"[i]) ExitProcess(18);
  g_enum_window = window;
  g_enum_count = 0;
  if (!EnumWindows(EnumProc, 0) || g_enum_count != 1) ExitProcess(19);
  if (!SetWindowTextW(window, L"Red")) ExitProcess(4);
  char name[4];
  if (GetWindowTextA(window, name, sizeof(name)) != 3 ||
      name[0] != 'R' || name[1] != 'e' || name[2] != 'd' || name[3] != 0)
    ExitProcess(5);
  if (!DestroyWindow(window)) ExitProcess(6);

  window = CreateWindowExA(0, (const char*)(ULONG_PTR)atom, "An", 0, 0, 0,
                           160, 120, 0, 0, instance, (void*)2);
  if (!window || g_creation_messages != 4) ExitProcess(7);
  if (!DestroyWindow(window)) ExitProcess(8);
  ExitThread(42);
}
