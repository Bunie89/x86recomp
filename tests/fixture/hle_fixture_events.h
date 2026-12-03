#pragma once
// Event handshakes for the HLE Windows integration companions. The fixture
// creates named events and passes their names through the environment; a
// companion's static initializer signals one and (for the staged loads)
// waits on another while the Windows loader is still inside LoadLibraryW.
//
// Test-only: these companions are never installed beside a game.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

// winbase.h defines GPTR as a GMEM flag; ddraw_types.h uses the name for a
// guest pointer type.
#ifdef GPTR
#undef GPTR
#endif

#include <string>

namespace hle_fixture {

inline std::wstring EnvName(const wchar_t* variable) {
  wchar_t buffer[512];
  const DWORD n = GetEnvironmentVariableW(variable, buffer, 512);
  return n && n < 512 ? std::wstring(buffer, n) : std::wstring();
}

inline void SignalEvent(const wchar_t* variable) {
  const std::wstring name = EnvName(variable);
  if (name.empty()) return;
  HANDLE event = OpenEventW(EVENT_MODIFY_STATE, FALSE, name.c_str());
  if (event) {
    SetEvent(event);
    CloseHandle(event);
  }
}

// A bounded wait: a missing fixture must not hang the loader forever.
// The bound is only a safety net; the fixture's own waits are much shorter
// and always signal the release, including on failure.
inline void WaitEvent(const wchar_t* variable, DWORD timeout_ms = 60000) {
  const std::wstring name = EnvName(variable);
  if (name.empty()) return;
  HANDLE event = OpenEventW(SYNCHRONIZE, FALSE, name.c_str());
  if (event) {
    WaitForSingleObject(event, timeout_ms);
    CloseHandle(event);
  }
}

}  // namespace hle_fixture
