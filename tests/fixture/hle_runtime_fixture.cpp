// Windows HLE companion integration fixture. It runs the real runtime's
// import resolution against real LoadLibraryW companion DLLs, not loader
// callbacks:
//
//   stage     a companion's static initializers publish every registration
//             kind, then block inside DllMain. Nothing may resolve until it
//             commits; concurrent resolvers wait and then agree.
//   fail-load a companion returns FALSE from DllMain after registering a
//             handler, declared export, data export and COM factory. The
//             OS load fails and no staged definition may survive.
//   data-fail a loaded companion's data initializer throws; the runtime
//             must report one fatal error naming the export.
//   dep       a parent companion implicitly loads a child; the child's
//             registrations stay staged until the parent commits, and a
//             nested request for the unsettled child is refused.
//   static-fallback
//             a game-provided static handler for a guest DLL that also has
//             a companion mapping resolves even when the companion is
//             missing or fails to load.
//   real-proc two unsettled hosts are requested by concurrent threads.
//   real-d3d  Direct3D 8 -> Direct3D 9 (d3d8 host links the d3d9 host).
//   real-audio Bink -> Miles (bink host links the mss32 host).
//   real-input DirectInput -> XInput (dinput8 host links the xinput host,
//             including its WMI COM factory).
//
// Every scenario runs in a fresh process. Use only the real HLE API and
// the actual Windows loader.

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

#include <atomic>
#include <barrier>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <string>
#include <thread>
#include <vector>

#include "runtime/hle/com.h"
#include "runtime/hle/hle.h"
#include "runtime/log.h"
#include "runtime/runtime.h"

namespace {

using recomp::gaddr;
using recomp::Prot;
using recomp::hle::CallThunk;
using recomp::hle::CompanionLoadRequests;
using recomp::hle::ExportRegistered;
using recomp::hle::ImportThunk;
using recomp::hle::ModuleHandle;
using recomp::hle::ProcAddress;

constexpr gaddr kGuidVa = 0x1000;
constexpr gaddr kFailGuidVa = 0x1040;
constexpr gaddr kWbemClsidVa = 0x1080;
constexpr gaddr kInvalidIidVa = 0x10C0;
constexpr gaddr kOutVa = 0x2000;
constexpr gaddr kStackBase = 0x10000;

int g_failures = 0;

void Check(bool ok, const char* what) {
  if (!ok) {
    std::fprintf(stderr, "FAIL: %s\n", what);
    ++g_failures;
  }
}

bool SetupGuest() {
  // A fatal error in this test is an expected outcome (data-fail), not a
  // game crash: do not leave a crash report in the user's data directory.
  recomp::g_fatal_report = nullptr;
  recomp::g_proc = new recomp::Process;
  recomp::g_proc->x64 = false;
  if (!recomp::g_proc->mem.Reserve(32)) {
    std::fprintf(stderr, "FAIL: cannot reserve the guest arena\n");
    return false;
  }
  if (!recomp::g_proc->mem.Commit(0x1000, 0x3000, Prot::RW) ||
      !recomp::g_proc->mem.Commit(kStackBase, 0x10000, Prot::RW)) {
    std::fprintf(stderr, "FAIL: cannot commit fixture guest pages\n");
    return false;
  }
  // The runtime commits this region before binding imports: thunk slots
  // read-only, the data-export half writable.
  if (!recomp::g_proc->mem.Commit(recomp::kThunkBase, recomp::kThunkRegionSize,
                          Prot::R) ||
      !recomp::g_proc->mem.Protect(recomp::kThunkBase + recomp::hle::kDataExportOffset,
                           recomp::kThunkRegionSize -
                               recomp::hle::kDataExportOffset,
                           Prot::RW)) {
    std::fprintf(stderr, "FAIL: cannot set up the thunk region\n");
    return false;
  }
  std::memset(recomp::GPtr(kInvalidIidVa), 0, 16);
  return true;
}

void WriteGuid(gaddr va, const recomp::guest::GUID& guid) {
  std::memcpy(recomp::GPtr(va), &guid, sizeof guid);
}

// Calls a resolved thunk as a 32-bit guest would. Every thread uses its own
// stack slot; the handler's stdcall pop is irrelevant after the call.
uint32_t CallHandler(gaddr thunk, std::initializer_list<uint32_t> args,
                     int slot = 0) {
  recomp::Ctx c{};
  const uint32_t sp = uint32_t(kStackBase) + uint32_t(slot % 16) * 0x100;
  recomp::Wr32(sp, 0xC0DEC0DE);
  int i = 0;
  for (uint32_t arg : args)
    recomp::Wr32(sp + 4 + 4 * uint32_t(i++), arg);
  c.esp = sp;
  CallThunk(c, thunk);
  return c.eax;
}

void RunThreads(int count, const std::function<void(int)>& body) {
  std::vector<std::thread> threads;
  threads.reserve(size_t(count));
  for (int i = 0; i < count; i++) threads.emplace_back(body, i);
  for (auto& t : threads) t.join();
}

std::wstring EventName(const wchar_t* suffix) {
  return std::wstring(L"Local\\x86recomp_hle_fixture_") + suffix + L"_" +
         std::to_wstring(GetCurrentProcessId());
}

void SetEventVariable(const wchar_t* variable, const std::wstring& name) {
  SetEnvironmentVariableW(variable, name.c_str());
}

bool Wait(HANDLE event, DWORD ms) {
  return WaitForSingleObject(event, ms) == WAIT_OBJECT_0;
}

void TestStage() {
  const std::wstring ready_name = EventName(L"ready");
  const std::wstring release_name = EventName(L"release");
  HANDLE ready = CreateEventW(nullptr, FALSE, FALSE, ready_name.c_str());
  HANDLE release = CreateEventW(nullptr, TRUE, FALSE, release_name.c_str());
  if (!ready || !release) {
    Check(false, "cannot create the stage fixture events");
    return;
  }
  SetEventVariable(L"X86RECOMP_HLE_FIXTURE_READY", ready_name);
  SetEventVariable(L"X86RECOMP_HLE_FIXTURE_RELEASE", release_name);
  const recomp::guest::GUID clsid = {
      0x87654321, 0x4321, 0x8765, {1, 2, 3, 4, 5, 6, 7, 8}};
  WriteGuid(kGuidVa, clsid);

  const gaddr module = ModuleHandle("dbghelp.dll");
  Check(module != 0, "dbghelp.dll has a module handle");

  std::atomic<uint32_t> first{0};
  std::thread a([&] {
    first = ProcAddress(module, "HleFixtureStageExport");
  });
  Check(Wait(ready, 15000), "stage companion reached its DllMain barrier");

  Check(!ExportRegistered("dbghelp.dll", "HleFixtureStageExport"),
        "handler is not published while DllMain runs");
  Check(!ExportRegistered("dbghelp.dll", "HleFixtureStageData"),
        "data export is not published while DllMain runs");
  Check(!ExportRegistered("dbghelp.dll", "HleFixtureStageDeclared"),
        "declared export is not published while DllMain runs");
  Check(recomp::com::FindCoClass(kGuidVa) == nullptr,
        "COM factory is not published while DllMain runs");

  std::atomic<bool> second_done{false};
  std::atomic<uint32_t> second{0};
  std::thread b([&] {
    second = ProcAddress(module, "HleFixtureStageExport");
    second_done.store(true, std::memory_order_release);
  });
  Sleep(250);
  Check(!second_done.load(std::memory_order_acquire),
        "a second resolver waits for the companion to finish loading");

  SetEvent(release);
  a.join();
  b.join();
  Check(first.load() != 0 && first.load() == second.load(),
        "both concurrent resolvers get the same published handler");

  Check(ExportRegistered("dbghelp.dll", "HleFixtureStageExport"),
        "handler is published after the load commits");
  Check(ExportRegistered("dbghelp.dll", "HleFixtureStageData"),
        "data export is published after the load commits");
  Check(ExportRegistered("dbghelp.dll", "HleFixtureStageDeclared"),
        "declared export is published after the load commits");

  recomp::com::CreateFn create = recomp::com::FindCoClass(kGuidVa);
  Check(create != nullptr, "COM factory is published after the load commits");
  if (create) {
    uint32_t out = 0xFFFFFFFF;
    Check(create(0, &out) == 0 && out == 0,
          "the published COM factory is callable");
  }

  const gaddr data = ProcAddress(module, "HleFixtureStageData");
  Check(data != 0 && recomp::Rd32(data) == 0xDEADBEEF,
        "the data export allocates and initializes its guest storage");
  Check(ProcAddress(module, "HleFixtureStageDeclared") != 0,
        "the declared export resolves to a thunk");
  Check(CallHandler(first.load(), {}) == 0x5A5A1234,
        "the published handler runs");

  const uint64_t before = CompanionLoadRequests();
  std::atomic<int> bad{0};
  RunThreads(4, [&](int slot) {
    for (int i = 0; i < 20000; i++)
      if (CallHandler(first.load(), {}, slot) != 0x5A5A1234) ++bad;
  });
  Check(bad == 0, "resolved calls keep returning the handler result");
  Check(CompanionLoadRequests() == before,
        "resolved calls never enter companion loading");

  CloseHandle(release);
  CloseHandle(ready);
}

void TestFailedLoad() {
  const std::wstring attach_name = EventName(L"attach");
  HANDLE attach = CreateEventW(nullptr, FALSE, FALSE, attach_name.c_str());
  if (!attach) {
    Check(false, "cannot create the failed-load fixture event");
    return;
  }
  SetEventVariable(L"X86RECOMP_HLE_FIXTURE_ATTACH", attach_name);
  const recomp::guest::GUID clsid = {
      0x11111111, 0x2222, 0x3333, {9, 8, 7, 6, 5, 4, 3, 2}};
  WriteGuid(kFailGuidVa, clsid);

  const gaddr module = ModuleHandle("opengl32.dll");
  Check(module != 0, "opengl32.dll has a module handle");
  Check(!Wait(attach, 0), "the failing companion has not initialized yet");

  Check(ProcAddress(module, "HleFixtureFailHandler") == 0,
        "GetProcAddress returns NULL when the companion's DllMain fails");
  Check(Wait(attach, 5000), "the failing companion ran its initializers once");

  Check(!ExportRegistered("opengl32.dll", "HleFixtureFailHandler"),
        "the failed load publishes no handler");
  Check(!ExportRegistered("opengl32.dll", "HleFixtureFailData"),
        "the failed load publishes no data export");
  Check(!ExportRegistered("opengl32.dll", "HleFixtureFailDeclared"),
        "the failed load publishes no declared export");
  Check(recomp::com::FindCoClass(kFailGuidVa) == nullptr,
        "the failed load publishes no COM factory");
  Check(GetModuleHandleW(L"librecomp_opengl.dll") == nullptr,
        "the failed companion is not left loaded");

  Check(ProcAddress(module, "HleFixtureFailHandler") == 0,
        "a failed companion keeps returning NULL");
  Check(!Wait(attach, 300),
        "a failed companion is not loaded again in this process");
  Check(!ExportRegistered("opengl32.dll", "HleFixtureFailHandler"),
        "the cached failure publishes nothing either");

  CloseHandle(attach);
}

uint64_t StaticHandler(recomp::Ctx&) { return 0x51A7; }

void TestStaticFallback() {
  // A game may implement a guest DLL itself (a static HLE module in the
  // game executable) while the runtime also knows a shared companion for
  // that name. The published static handler must be usable without the
  // companion, and must win over a failed companion load.
  recomp::hle::Registrar xlive_handler{"xlive.dll", "HleFixtureStaticOnly", 0,
                                       &StaticHandler};
  const gaddr xlive = ImportThunk("xlive.dll", "HleFixtureStaticOnly");
  Check(xlive != 0, "the static handler has an import thunk");
  const uint64_t before = CompanionLoadRequests();
  Check(CallHandler(xlive, {}) == 0x51A7,
        "a static handler runs without loading a missing companion");
  Check(CompanionLoadRequests() == before,
        "a seeded static handler does not enter companion loading");

  // A thunk may predate the static handler: AddSlot's slot then has no
  // cached definition, and the first call must still use the handler that
  // was published after the companion load failed.
  const gaddr late = ImportThunk("opengl32.dll", "HleFixtureStaticLate");
  recomp::hle::Registrar late_handler{"opengl32.dll", "HleFixtureStaticLate",
                                      0, &StaticHandler};
  Check(late != 0, "a thunk created before the handler exists");
  Check(CallHandler(late, {}) == 0x51A7,
        "CallThunk falls back to a handler published after a failed load");

  recomp::hle::Registrar opengl_handler{"opengl32.dll", "HleFixtureStaticProc",
                                       0, &StaticHandler};
  const gaddr opengl =
      ProcAddress(ModuleHandle("opengl32.dll"), "HleFixtureStaticProc");
  Check(opengl != 0,
        "GetProcAddress uses a published static handler after a failed load");
  Check(CallHandler(opengl, {}) == 0x51A7,
        "the static GetProcAddress handler runs");
}

void TestDataFailure() {
  const std::wstring attach_name = EventName(L"attach");
  HANDLE attach = CreateEventW(nullptr, FALSE, FALSE, attach_name.c_str());
  if (!attach) {
    Check(false, "cannot create the data-failure fixture event");
    return;
  }
  SetEventVariable(L"X86RECOMP_HLE_FIXTURE_ATTACH", attach_name);

  const gaddr module = ModuleHandle("xinput1_3.dll");
  Check(module != 0, "xinput1_3.dll has a module handle");
  Check(ProcAddress(module, "HleFixtureDataFailHandler") != 0,
        "the data-failure companion loads normally");
  Check(ExportRegistered("xinput1_3.dll", "HleFixtureDataFailData"),
        "the failing data export is published before first use");
  std::fprintf(stderr, "data export registered: %d\n",
               ExportRegistered("xinput1_3.dll", "HleFixtureDataFailData") ? 1
                                                                          : 0);

  std::fprintf(stderr,
               "initializing the data export whose initializer throws\n");
  // DataAddress reports the initializer's exception as a fatal error
  // naming dll!name. The CTest script checks the exit code and message.
  ProcAddress(module, "HleFixtureDataFailData");
  Check(false, "a failed data export must not return a usable address");
  CloseHandle(attach);
}

void TestDependency() {
  const std::wstring ready_name = EventName(L"ready2");
  const std::wstring release_name = EventName(L"release2");
  HANDLE ready = CreateEventW(nullptr, FALSE, FALSE, ready_name.c_str());
  HANDLE release = CreateEventW(nullptr, TRUE, FALSE, release_name.c_str());
  if (!ready || !release) {
    Check(false, "cannot create the dependency fixture events");
    return;
  }
  SetEventVariable(L"X86RECOMP_HLE_FIXTURE_READY2", ready_name);
  SetEventVariable(L"X86RECOMP_HLE_FIXTURE_RELEASE2", release_name);

  const gaddr parent = ImportThunk("d3d8.dll", "HleFixtureParentHandler");
  Check(parent != 0, "the parent import has a thunk");
  std::atomic<uint32_t> parent_result{0xFFFFFFFF};
  std::thread loader([&] { parent_result = CallHandler(parent, {}); });
  Check(Wait(ready, 15000), "the parent companion reached its DllMain barrier");

  Check(GetModuleHandleW(L"librecomp_d3d9.dll") != nullptr,
        "the child host is loaded by the parent's import table");
  Check(!ExportRegistered("d3d8.dll", "HleFixtureParentHandler"),
        "the parent's handler is staged while it loads");
  Check(!ExportRegistered("d3d9.dll", "HleFixtureChildHandler"),
        "the dependency's handler is staged with the parent");

  std::atomic<bool> child_done{false};
  std::atomic<uint32_t> child_thunk{0};
  std::thread child([&] {
    child_thunk = ProcAddress(ModuleHandle("d3d9.dll"),
                              "HleFixtureChildHandler");
    child_done.store(true, std::memory_order_release);
  });
  Sleep(250);
  Check(!child_done.load(std::memory_order_acquire),
        "a resolver for the dependency waits for the parent's commit");

  SetEvent(release);
  loader.join();
  child.join();
  Check(parent_result.load() == 0xD8D8, "the parent handler runs");
  Check(child_thunk.load() != 0,
        "the implicitly loaded dependency resolves after the commit");
  Check(ExportRegistered("d3d8.dll", "HleFixtureParentHandler") &&
            ExportRegistered("d3d9.dll", "HleFixtureChildHandler"),
        "both parent and dependency registrations are published");
  Check(CallHandler(child_thunk.load(), {}) == 0xD9D9,
        "the dependency's handler runs");

  HMODULE parent_module = GetModuleHandleW(L"librecomp_d3d8.dll");
  Check(parent_module != nullptr, "the parent host module is loaded");
  if (parent_module) {
    auto nested =
        reinterpret_cast<uint32_t (*)()>(GetProcAddress(parent_module,
                                                        "HleFixtureNestedResult"));
    Check(nested != nullptr, "the parent exposes its nested probe result");
    if (nested)
      Check(nested() == 0,
            "a nested request for the unsettled dependency is refused");
    auto child_magic = reinterpret_cast<uint32_t (*)()>(
        GetProcAddress(parent_module, "HleFixtureChildMagicSeen"));
    Check(child_magic != nullptr && child_magic() == 0xD9D9D9D9,
          "the parent calls into the implicitly loaded child");
  }

  CloseHandle(release);
  CloseHandle(ready);
}

void TestRealD3D() {
  const gaddr thunk =
      ImportThunk("d3d8.dll", "IDirect3D8::RegisterSoftwareDevice");
  Check(thunk != 0, "Direct3D 8's handler has a thunk");
  std::atomic<int> bad{0};
  RunThreads(8, [&](int slot) {
    if (CallHandler(thunk, {0, 0}, slot) != 0) ++bad;
  });
  Check(bad == 0, "concurrent first calls through Direct3D 8 succeed");
  Check(GetModuleHandleW(L"librecomp_d3d8.dll") != nullptr,
        "the Direct3D 8 companion is loaded");
  Check(GetModuleHandleW(L"librecomp_d3d9.dll") != nullptr,
        "the Direct3D 9 companion is loaded as its dependency");

  // The d3d9 host was loaded implicitly, so its own managed-load entry has
  // not been used yet. Its handlers were published with the d3d8 commit.
  const gaddr module = ModuleHandle("d3d9.dll");
  const gaddr status = ProcAddress(module, "D3DPERF_GetStatus");
  Check(status != 0,
        "Direct3D 9 handlers from an implicit dependency resolve");
  Check(status && CallHandler(status, {}) == 0,
        "the implicitly loaded Direct3D 9 handler runs");

  std::vector<uint32_t> results(8, 0);
  RunThreads(8, [&](int i) {
    results[size_t(i)] = ProcAddress(module, "D3DPERF_QueryRepeatFrame");
  });
  bool same = results[0] != 0;
  for (uint32_t r : results) same = same && r == results[0];
  Check(same, "concurrent GetProcAddress calls agree on the d3d9 thunk");

  const uint64_t before = CompanionLoadRequests();
  RunThreads(4, [&](int slot) {
    for (int i = 0; i < 20000; i++)
      if (CallHandler(thunk, {0, 0}, slot) != 0) ++bad;
  });
  Check(bad == 0, "resolved Direct3D 8 calls keep succeeding");
  Check(CompanionLoadRequests() == before,
        "resolved Direct3D 8 calls never enter companion loading");
}

void TestConcurrentProcAddress() {
  // Two different real hosts, both unresolved, requested at the same time
  // by four threads each. The load gate must serialize their OS loads
  // without either group observing a half-published companion.
  const gaddr d3d9 = ModuleHandle("d3d9.dll");
  const gaddr bink = ModuleHandle("binkw32.dll");
  Check(d3d9 != 0 && bink != 0, "both hosts have module handles");
  std::vector<uint32_t> d3d_results(4, 0), bink_results(4, 0);
  std::barrier start(8);
  RunThreads(8, [&](int i) {
    start.arrive_and_wait();
    if (i < 4)
      d3d_results[size_t(i)] = ProcAddress(d3d9, "D3DPERF_GetStatus");
    else
      bink_results[size_t(i - 4)] =
          ProcAddress(bink, "_BinkSetSoundTrack@4");
  });
  bool d3d_same = d3d_results[0] != 0;
  bool bink_same = bink_results[0] != 0;
  for (uint32_t r : d3d_results) d3d_same = d3d_same && r == d3d_results[0];
  for (uint32_t r : bink_results) bink_same = bink_same && r == bink_results[0];
  Check(d3d_same, "concurrent first GetProcAddress calls agree on d3d9");
  Check(bink_same, "concurrent first GetProcAddress calls agree on Bink");
  Check(CallHandler(d3d_results[0], {}) == 0,
        "the concurrently resolved d3d9 handler runs");
  Check(CallHandler(bink_results[0], {0}) == 0,
        "the concurrently resolved Bink handler runs");
  Check(GetModuleHandleW(L"librecomp_d3d9.dll") != nullptr &&
            GetModuleHandleW(L"librecomp_bink.dll") != nullptr &&
            GetModuleHandleW(L"librecomp_mss32.dll") != nullptr,
        "both first loads and Bink's dependency completed");
}

void TestRealAudio() {
  const gaddr thunk = ImportThunk("binkw32.dll", "_BinkSetSoundTrack@4");
  Check(thunk != 0, "Bink's handler has a thunk");
  std::atomic<int> bad{0};
  RunThreads(8, [&](int slot) {
    if (CallHandler(thunk, {0}, slot) != 0) ++bad;
  });
  Check(bad == 0, "concurrent first calls through Bink succeed");
  Check(GetModuleHandleW(L"librecomp_bink.dll") != nullptr,
        "the Bink companion is loaded");
  Check(GetModuleHandleW(L"librecomp_mss32.dll") != nullptr,
        "the Miles companion is loaded as its dependency");

  Check(ProcAddress(ModuleHandle("mss32.dll"), "_AIL_startup@0") != 0,
        "Miles handlers from an implicit Bink dependency resolve");
  Check(ProcAddress(ModuleHandle("binkw32.dll"), "_BinkWait@4") != 0,
        "Bink's own handler resolves through GetProcAddress");

  const uint64_t before = CompanionLoadRequests();
  RunThreads(4, [&](int slot) {
    for (int i = 0; i < 20000; i++)
      if (CallHandler(thunk, {0}, slot) != 0) ++bad;
  });
  Check(bad == 0, "resolved Bink calls keep succeeding");
  Check(CompanionLoadRequests() == before,
        "resolved Bink calls never enter companion loading");
}

void TestRealInput() {
  const gaddr thunk = ImportThunk("dinput8.dll", "DirectInput8Create");
  Check(thunk != 0, "DirectInput's handler has a thunk");
  std::atomic<int> bad{0};
  RunThreads(8, [&](int slot) {
    const uint32_t out = uint32_t(kOutVa) + uint32_t(slot) * 16;
    if (CallHandler(thunk, {0, 0x0800, uint32_t(kInvalidIidVa), out, 0},
                    slot) != 0x80004002)
      ++bad;
    if (recomp::Rd32(out) != 0) ++bad;
  });
  Check(bad == 0, "concurrent first calls through DirectInput succeed");
  Check(GetModuleHandleW(L"librecomp_dinput8.dll") != nullptr,
        "the DirectInput companion is loaded");
  Check(GetModuleHandleW(L"librecomp_xinput.dll") != nullptr,
        "the XInput companion is loaded as its dependency");

  const recomp::guest::GUID wbem_locator = {
      0x4590F811, 0x1D3A, 0x11D0,
      {0x89, 0x1F, 0x00, 0xAA, 0x00, 0x4B, 0x2E, 0x24}};
  WriteGuid(kWbemClsidVa, wbem_locator);
  Check(recomp::com::FindCoClass(kWbemClsidVa) != nullptr,
        "the implicit XInput dependency registered its WMI COM factory");
  Check(ProcAddress(ModuleHandle("xinput1_3.dll"), "#2") != 0,
        "XInput handlers from the implicit dependency resolve");

  const uint64_t before = CompanionLoadRequests();
  RunThreads(4, [&](int slot) {
    for (int i = 0; i < 20000; i++) {
      const uint32_t out = uint32_t(kOutVa) + 0x100 + uint32_t(slot) * 16;
      if (CallHandler(thunk, {0, 0x0800, uint32_t(kInvalidIidVa), out, 0},
                      slot) != 0x80004002)
        ++bad;
    }
  });
  Check(bad == 0, "resolved DirectInput calls keep succeeding");
  Check(CompanionLoadRequests() == before,
        "resolved DirectInput calls never enter companion loading");
}

}  // namespace

int main(int argc, char** argv) {
  if (argc != 2) {
    std::fprintf(stderr,
                 "usage: hle_runtime_fixture "
                 "<stage|fail-load|data-fail|dep|static-fallback|real-proc|"
                 "real-d3d|real-audio|real-input>\n");
    return 2;
  }
  if (!SetupGuest()) return 2;
  const std::string scenario = argv[1];
  if (scenario == "stage")
    TestStage();
  else if (scenario == "fail-load")
    TestFailedLoad();
  else if (scenario == "data-fail")
    TestDataFailure();
  else if (scenario == "dep")
    TestDependency();
  else if (scenario == "static-fallback")
    TestStaticFallback();
  else if (scenario == "real-proc")
    TestConcurrentProcAddress();
  else if (scenario == "real-d3d")
    TestRealD3D();
  else if (scenario == "real-audio")
    TestRealAudio();
  else if (scenario == "real-input")
    TestRealInput();
  else {
    std::fprintf(stderr, "unknown scenario: %s\n", scenario.c_str());
    return 2;
  }
  if (g_failures) {
    std::fprintf(stderr, "%d failure(s)\n", g_failures);
    return 1;
  }
  std::printf("%s: ok\n", scenario.c_str());
  return 0;
}
