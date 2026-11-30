// Small portability helpers for the tests: setting an environment variable,
// a process id, unique temporary names, and a std::filesystem::path as the
// narrow string the CRT and the runtime use on every host.

#pragma once

#include <atomic>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <string>

#if defined(_WIN32)
#include <process.h>
#else
#include <unistd.h>
#endif

inline void TestSetEnv(const char* name, const std::string& value) {
#if defined(_WIN32)
  _putenv_s(name, value.c_str());
#else
  setenv(name, value.c_str(), 1);
#endif
}

// The per-user data directory the runtime uses on this host: XDG_DATA_HOME
// on POSIX, %LOCALAPPDATA% (then %APPDATA%) on Windows.
inline void TestSetDataDir(const std::string& value) {
  TestSetEnv("XDG_DATA_HOME", value);
#if defined(_WIN32)
  TestSetEnv("LOCALAPPDATA", value);
  TestSetEnv("APPDATA", value);
#endif
}

inline int TestProcessId() {
#if defined(_WIN32)
  return _getpid();
#else
  return int(getpid());
#endif
}

inline std::string TestUniqueName(const char* prefix) {
  static std::atomic<unsigned> counter{0};
  return std::string(prefix) + "-" + std::to_string(TestProcessId()) + "-" +
         std::to_string(static_cast<unsigned long>(std::time(nullptr))) + "-" +
         std::to_string(counter++);
}

inline std::string TestPath(const std::filesystem::path& p) {
  return p.string();
}
