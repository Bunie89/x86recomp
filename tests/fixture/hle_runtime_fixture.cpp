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
//   xinput32, xinput64
//             every implemented XInput 1.3/1.4/9.1.0 export by name and
//             ordinal from a 32- or 64-bit guest: guest GetProcAddress,
//             static imports, native index/flag/null return codes, the
//             virtual pad's outputs, and the missing-export/LastError path.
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
#include <future>
#include <string>
#include <thread>
#include <vector>

#include "runtime/hle/com.h"
#include "runtime/hle/hle.h"
#include "runtime/hle/user32_window.h"
#include "runtime/log.h"
#include "runtime/runtime.h"

namespace {

using recomp::gaddr;
using recomp::Prot;
using recomp::hle::CallThunk;
using recomp::hle::CompanionLoadGateWaiters;
using recomp::hle::CompanionLoadRequests;
using recomp::hle::CompanionWaiters;
using recomp::hle::ExportRegistered;
using recomp::hle::ImportThunk;
using recomp::hle::ModuleHandle;
using recomp::hle::NormaliseDll;
using recomp::hle::ProcAddress;

constexpr gaddr kGuidVa = 0x1000;
constexpr gaddr kFailGuidVa = 0x1040;
constexpr gaddr kWbemClsidVa = 0x1080;
constexpr gaddr kInvalidIidVa = 0x10C0;
constexpr gaddr kOutVa = 0x2000;
constexpr gaddr kStackBase = 0x10000;
constexpr gaddr kStrVa = 0x18000;  // guest strings for the module API

int g_failures = 0;

void Check(bool ok, const char* what) {
  if (!ok) {
    std::fprintf(stderr, "FAIL: %s\n", what);
    ++g_failures;
  }
}

bool SetupGuest(bool x64 = false) {
  // A fatal error in this test is an expected outcome (data-fail), not a
  // game crash: do not leave a crash report in the user's data directory.
  recomp::g_fatal_report = nullptr;
  recomp::g_proc = new recomp::Process;
  recomp::g_proc->x64 = x64;
  const gaddr base = x64 ? recomp::kUserLo64 : 0;
  const gaddr thunks = x64 ? recomp::kThunkBase64 : recomp::kThunkBase;
  if (!recomp::g_proc->mem.Reserve(x64 ? recomp::kArenaBits64 : 32)) {
    std::fprintf(stderr, "FAIL: cannot reserve the guest arena\n");
    return false;
  }
  if (!recomp::g_proc->mem.Commit(base + 0x1000, 0x3000, Prot::RW) ||
      !recomp::g_proc->mem.Commit(base + kStackBase, 0x10000, Prot::RW)) {
    std::fprintf(stderr, "FAIL: cannot commit fixture guest pages\n");
    return false;
  }
  // The runtime commits this region before binding imports: thunk slots
  // read-only, the data-export half writable.
  if (!recomp::g_proc->mem.Commit(thunks, recomp::kThunkRegionSize,
                          Prot::R) ||
      !recomp::g_proc->mem.Protect(thunks + recomp::hle::kDataExportOffset,
                           recomp::kThunkRegionSize -
                               recomp::hle::kDataExportOffset,
                           Prot::RW)) {
    std::fprintf(stderr, "FAIL: cannot set up the thunk region\n");
    return false;
  }
  std::memset(recomp::GPtr(base + kInvalidIidVa), 0, 16);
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

// Poll a state a test has to observe, rather than sleeping for a fixed
// period and treating "still not done" as proof of synchronization.
bool WaitFor(const std::function<bool()>& predicate, DWORD timeout_ms = 5000) {
  const ULONGLONG deadline = GetTickCount64() + timeout_ms;
  while (!predicate()) {
    if (GetTickCount64() >= deadline) return false;
    Sleep(1);
  }
  return true;
}

void WriteStr(gaddr va, const char* s) {
  std::memcpy(recomp::GPtr(va), s, std::strlen(s) + 1);
}

void TestStage() {
  const std::wstring ready_name = EventName(L"ready");
  const std::wstring release_name = EventName(L"release");
  const std::wstring load_go_name = EventName(L"load_go");
  const std::wstring resolve_go_name = EventName(L"resolve_go");
  const std::wstring resolver_ready_name = EventName(L"resolver_ready");
  const std::wstring resolver_entered_name = EventName(L"resolver_entered");
  HANDLE ready = CreateEventW(nullptr, FALSE, FALSE, ready_name.c_str());
  HANDLE release = CreateEventW(nullptr, TRUE, FALSE, release_name.c_str());
  HANDLE load_go = CreateEventW(nullptr, TRUE, FALSE, load_go_name.c_str());
  HANDLE resolve_go = CreateEventW(nullptr, TRUE, FALSE, resolve_go_name.c_str());
  HANDLE resolver_ready =
      CreateEventW(nullptr, FALSE, FALSE, resolver_ready_name.c_str());
  HANDLE resolver_entered =
      CreateEventW(nullptr, FALSE, FALSE, resolver_entered_name.c_str());
  if (!ready || !release || !load_go || !resolve_go || !resolver_ready ||
      !resolver_entered) {
    Check(false, "cannot create the stage fixture events");
    for (HANDLE event : {ready, release, load_go, resolve_go, resolver_ready,
                         resolver_entered})
      if (event) CloseHandle(event);
    return;
  }
  SetEventVariable(L"X86RECOMP_HLE_FIXTURE_READY", ready_name);
  SetEventVariable(L"X86RECOMP_HLE_FIXTURE_RELEASE", release_name);
  const recomp::guest::GUID clsid = {
      0x87654321, 0x4321, 0x8765, {1, 2, 3, 4, 5, 6, 7, 8}};
  WriteGuid(kGuidVa, clsid);

  const gaddr module = ModuleHandle("dbghelp.dll");
  Check(module != 0, "dbghelp.dll has a module handle");

  std::atomic<uint32_t> first{0}, second{0};
  std::atomic<bool> loader_started{false}, resolver_started{false};
  // Both threads exist before the load begins. Windows does not run a
  // thread created after another thread has entered DllMain until that
  // initialization finishes, so creating the resolver later would prove
  // nothing about the HLE's own wait. Even a resolver created before the
  // load can still be blocked at thread startup if it has not been
  // scheduled when the loader lock is taken, so it signals resolver_ready
  // before waiting for its turn.
  std::thread loader([&] {
    if (!Wait(load_go, 30000)) return;
    loader_started = true;
    first = ProcAddress(module, "HleFixtureStageExport");
  });
  std::thread resolver([&] {
    SetEvent(resolver_ready);
    if (!Wait(resolve_go, 30000)) return;
    resolver_started = true;
    SetEvent(resolver_entered);
    second = ProcAddress(module, "HleFixtureStageExport");
  });
  Check(Wait(resolver_ready, 15000),
        "the stage resolver thread is running before the load");
  SetEvent(load_go);
  Check(Wait(ready, 15000), "stage companion reached its DllMain barrier");
  SetEvent(resolve_go);
  const bool entered = Wait(resolver_entered, 15000);
  Check(entered, "the second resolver entered GetProcAddress");
  const bool waiting =
      WaitFor([&] { return CompanionWaiters("dbghelp.dll") >= 1; });
  if (!waiting) {
    std::fprintf(stderr,
                 "FAIL: resolver did not wait in the HLE (entered=%d waiters=%zu "
                 "gate=%zu registered=%d)\n",
                 entered ? 1 : 0, CompanionWaiters("dbghelp.dll"),
                 CompanionLoadGateWaiters(),
                 ExportRegistered("dbghelp.dll", "HleFixtureStageExport") ? 1 : 0);
    Check(false, "the second resolver waits inside the HLE companion load");
  }

  Check(!ExportRegistered("dbghelp.dll", "HleFixtureStageExport"),
        "handler is not published while DllMain runs");
  Check(!ExportRegistered("dbghelp.dll", "HleFixtureStageData"),
        "data export is not published while DllMain runs");
  Check(!ExportRegistered("dbghelp.dll", "HleFixtureStageDeclared"),
        "declared export is not published while DllMain runs");
  Check(recomp::com::FindCoClass(kGuidVa) == nullptr,
        "COM factory is not published while DllMain runs");

  SetEvent(release);
  loader.join();
  resolver.join();
  Check(loader_started && resolver_started, "both stage threads ran");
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

  // Published definitions are complete: resolving them again must not
  // consult the loader at all.
  const uint64_t before = CompanionLoadRequests();
  Check(ProcAddress(module, "HleFixtureStageExport") == first.load(),
        "GetProcAddress returns the published handler thunk");
  const gaddr data = ProcAddress(module, "HleFixtureStageData");
  Check(data != 0 && recomp::Rd32(data) == 0xDEADBEEF,
        "the data export allocates and initializes its guest storage");
  Check(ProcAddress(module, "HleFixtureStageDeclared") != 0,
        "the declared export resolves to a thunk");
  Check(CompanionLoadRequests() == before,
        "published definitions never request companion loading");
  Check(CallHandler(first.load(), {}) == 0x5A5A1234,
        "the published handler runs");

  std::atomic<int> bad{0};
  RunThreads(4, [&](int slot) {
    for (int i = 0; i < 20000; i++)
      if (CallHandler(first.load(), {}, slot) != 0x5A5A1234) ++bad;
  });
  Check(bad == 0, "resolved calls keep returning the handler result");
  Check(CompanionLoadRequests() == before,
        "resolved calls never enter companion loading");

  CloseHandle(resolver_entered);
  CloseHandle(resolver_ready);
  CloseHandle(resolve_go);
  CloseHandle(load_go);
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
  // cached definition, and the first call must still use the handler
  // published after the slot was created, without loading the companion.
  const gaddr late = ImportThunk("opengl32.dll", "HleFixtureStaticLate");
  recomp::hle::Registrar late_handler{"opengl32.dll", "HleFixtureStaticLate",
                                      0, &StaticHandler};
  Check(late != 0, "a thunk created before the handler exists");
  const uint64_t before_late = CompanionLoadRequests();
  Check(CallHandler(late, {}) == 0x51A7,
        "CallThunk uses a handler published after the slot was created");
  Check(CompanionLoadRequests() == before_late,
        "a late static handler does not enter companion loading");

  recomp::hle::Registrar opengl_handler{"opengl32.dll", "HleFixtureStaticProc",
                                       0, &StaticHandler};
  const uint64_t before_proc = CompanionLoadRequests();
  const gaddr opengl =
      ProcAddress(ModuleHandle("opengl32.dll"), "HleFixtureStaticProc");
  Check(opengl != 0,
        "GetProcAddress uses a published static handler after a failed load");
  Check(CompanionLoadRequests() == before_proc,
        "a published static handler does not request a companion load");
  Check(CallHandler(opengl, {}) == 0x51A7,
        "the static GetProcAddress handler runs");
}

void InitStaticData(gaddr address) { recomp::Wr32(address, 0x13572468); }

void TestModules() {
  // A data export that is already published before an image's imports are
  // bound resolves to its guest data address, not a function thunk. A
  // definition that exists only in a not-yet-loaded companion cannot be
  // known at bind time; SWARC_INTEGRATION.md records that limitation.
  static recomp::hle::DataExport data_export{
      "fixture_data.dll", "HleFixtureStaticData", 4, &InitStaticData};
  const gaddr data = ImportThunk("fixture_data.dll", "HleFixtureStaticData");
  Check(data != 0, "a published data export binds to an import");
  Check(data >= recomp::kThunkBase + recomp::hle::kDataExportOffset &&
            data < recomp::kThunkBase + recomp::kThunkRegionSize,
        "the data import lies in the data-export half of the thunk region");
  Check(data % 16 == 0, "the data import is 16-byte aligned");
  Check(recomp::Rd32(data) == 0x13572468,
        "the data import is initialized before binding returns");

  const char* names[] = {
      "kernel32.dll", "user32.dll",    "gdi32.dll",    "advapi32.dll",
      "ole32.dll",    "version.dll",   "winmm.dll",    "wsock32.dll",
      "ddraw.dll",    "mss32.dll",     "binkw32.dll",  "dbghelp.dll",
      "imm32.dll",    "shfolder.dll",  "ntdll.dll",    "opengl32.dll",
      "d3d9.dll",     "d3dx9_35.dll",  "d3dx9_42.dll", "xinput1_3.dll",
      "d3d8.dll",     "dinput8.dll",   "dsound.dll",   "xlive.dll",
      "xinput1_4.dll", "xinput9_1_0.dll", "ucrtbase.dll", "msvcp140.dll",
      "vcruntime140.dll", "wmvcore.dll", "sdl2.dll",    "galaxy64.dll",
      "ws2_32.dll",   "shell32.dll",   "shlwapi.dll",  "wininet.dll",
      "wintrust.dll", "crypt32.dll",   "powrprof.dll", "oleaut32.dll",
      "vcruntime140_1.dll"};
  constexpr size_t kNameCount = sizeof(names) / sizeof(names[0]);
  const gaddr region = recomp::hle::kModuleRegion;
  const gaddr region_end = region + recomp::hle::kModuleRegionSize;
  std::vector<gaddr> handles;
  for (const char* name : names) {
    const gaddr handle = ModuleHandle(name);
    if (!handle) {
      std::fprintf(stderr, "FAIL: %s has no module handle\n", name);
      ++g_failures;
      continue;
    }
    if (handle < region || handle >= region_end ||
        (handle - region) % 0x10000 != 0) {
      std::fprintf(stderr, "FAIL: %s has a bad module handle %llX\n", name,
                   (unsigned long long)handle);
      ++g_failures;
      continue;
    }
    for (gaddr other : handles) {
      if (other == handle) {
        std::fprintf(stderr, "FAIL: %s shares a module handle\n", name);
        ++g_failures;
      }
    }
    handles.push_back(handle);
  }
  Check(handles.size() == kNameCount, "every provided DLL has a module handle");

  Check(ModuleHandle("d3d8") == ModuleHandle("D3D8.DLL"),
        "module names are case-insensitive and default to .dll");
  Check(ModuleHandle("C:\\Windows\\System32\\DSOUND.DLL") ==
            ModuleHandle("dsound.dll"),
        "module names ignore directories");
  Check(ModuleHandle("api-ms-win-crt-runtime-l1-1-0.dll") ==
            ModuleHandle("ucrtbase.dll"),
        "the CRT API set aliases to ucrtbase.dll");
  Check(NormaliseDll("C:\\Windows\\System32\\D3D8.DLL") == "d3d8.dll",
        "NormaliseDll lowercases, strips directories and keeps the extension");
  Check(NormaliseDll("api-ms-win-crt-runtime-l1-1-0.dll") == "ucrtbase.dll",
        "NormaliseDll maps the CRT API sets");
  Check(ModuleHandle("not-provided.dll") == 0 && ModuleHandle("") == 0,
        "unknown module names have no handle");

  const gaddr shell = ModuleHandle("shell32.dll");
  const uint64_t before = CompanionLoadRequests();
  Check(ProcAddress(shell, "SHGetFolderPathA") != 0,
        "a shell32 handler resolves");
  Check(ProcAddress(ModuleHandle("shlwapi.dll"), "PathAppendA") != 0,
        "a shlwapi handler resolves");
  Check(ProcAddress(ModuleHandle("powrprof.dll"), "CallNtPowerInformation") != 0,
        "a powrprof handler resolves");
  Check(ProcAddress(ModuleHandle("oleaut32.dll"), "#2") != 0,
        "an oleaut32 ordinal resolves");
  Check(ProcAddress(ModuleHandle("ws2_32.dll"), "WSAStartup") != 0,
        "a ws2_32 handler resolves");
  Check(CompanionLoadRequests() == before,
        "runtime-only handlers never request a companion load");
  const uint64_t before_ucrt = CompanionLoadRequests();
  Check(ProcAddress(ModuleHandle("vcruntime140_1.dll"), "__CxxFrameHandler4") != 0,
        "a vcruntime140_1 handler resolves through the ucrt companion");
  Check(CompanionLoadRequests() > before_ucrt,
        "vcruntime140_1 loads its mapped ucrt companion");
  Check(GetModuleHandleW(L"librecomp_ucrt.dll") != nullptr,
        "the ucrt companion is loaded for vcruntime140_1");
  Check(ProcAddress(shell + 1, "SHGetFolderPathA") == 0,
        "an unaligned module handle is rejected");
  const gaddr last_slot =
      region + (recomp::hle::kModuleRegionSize / 0x10000 - 1) * 0x10000;
  Check(ProcAddress(last_slot, "x") == 0,
        "a handle past the provided table is rejected");
  Check(ProcAddress(0, "x") == 0 && ProcAddress(region - 1, "x") == 0,
        "a handle outside the module region is rejected");

  // The guest-facing kernel32 path must reach the same pseudo handles and
  // the same lazy companion resolution as a statically bound import.
  const gaddr load_library = ImportThunk("kernel32.dll", "LoadLibraryA");
  const gaddr get_module = ImportThunk("kernel32.dll", "GetModuleHandleA");
  const gaddr get_proc = ImportThunk("kernel32.dll", "GetProcAddress");
  Check(load_library && get_module && get_proc,
        "the module API handlers resolve");
  const gaddr dinput = ModuleHandle("dinput8.dll");
  WriteStr(kStrVa, "dinput8.dll");
  Check(uint32_t(CallHandler(load_library, {uint32_t(kStrVa)})) == dinput,
        "LoadLibraryA returns the dinput8 pseudo handle");
  WriteStr(kStrVa, "DINPUT8.DLL");
  Check(uint32_t(CallHandler(get_module, {uint32_t(kStrVa)})) == dinput,
        "GetModuleHandleA normalizes dinput8.dll");
  WriteStr(kStrVa, "DirectInput8Create");
  const uint32_t proc =
      uint32_t(CallHandler(get_proc, {uint32_t(dinput), uint32_t(kStrVa)}));
  Check(proc != 0 && proc == ProcAddress(dinput, "DirectInput8Create"),
        "GetProcAddress resolves a dinput8 companion export");
  Check(GetModuleHandleW(L"librecomp_dinput8.dll") != nullptr,
        "the dinput8 companion loaded through the guest API");

  const gaddr h32 = ModuleHandle("d3d8.dll");
  recomp::g_proc->x64 = true;
  const gaddr h64 = ModuleHandle("d3d8.dll");
  recomp::g_proc->x64 = false;
  Check(h64 > 0xFFFFFFFFull && h64 % 0x10000 == 0 && h64 != h32,
        "x64 module handles are above 4 GiB, aligned and distinct");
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
  const std::wstring load_go_name = EventName(L"load_go2");
  const std::wstring resolve_go_name = EventName(L"resolve_go2");
  const std::wstring parent_ready_name = EventName(L"parent_ready2");
  const std::wstring child_ready_name = EventName(L"child_ready2");
  const std::wstring parent_entered_name = EventName(L"parent_entered2");
  const std::wstring child_entered_name = EventName(L"child_entered2");
  HANDLE ready = CreateEventW(nullptr, FALSE, FALSE, ready_name.c_str());
  HANDLE release = CreateEventW(nullptr, TRUE, FALSE, release_name.c_str());
  HANDLE load_go = CreateEventW(nullptr, TRUE, FALSE, load_go_name.c_str());
  HANDLE resolve_go = CreateEventW(nullptr, TRUE, FALSE, resolve_go_name.c_str());
  HANDLE parent_ready =
      CreateEventW(nullptr, FALSE, FALSE, parent_ready_name.c_str());
  HANDLE child_ready =
      CreateEventW(nullptr, FALSE, FALSE, child_ready_name.c_str());
  HANDLE parent_entered =
      CreateEventW(nullptr, FALSE, FALSE, parent_entered_name.c_str());
  HANDLE child_entered =
      CreateEventW(nullptr, FALSE, FALSE, child_entered_name.c_str());
  if (!ready || !release || !load_go || !resolve_go || !parent_ready ||
      !child_ready || !parent_entered || !child_entered) {
    Check(false, "cannot create the dependency fixture events");
    for (HANDLE event : {ready, release, load_go, resolve_go, parent_ready,
                         child_ready, parent_entered, child_entered})
      if (event) CloseHandle(event);
    return;
  }
  SetEventVariable(L"X86RECOMP_HLE_FIXTURE_READY2", ready_name);
  SetEventVariable(L"X86RECOMP_HLE_FIXTURE_RELEASE2", release_name);

  const gaddr parent = ImportThunk("d3d8.dll", "HleFixtureParentHandler");
  Check(parent != 0, "the parent import has a thunk");
  std::atomic<uint32_t> parent_result{0xFFFFFFFF}, parent_proc{0}, child_proc{0};
  std::atomic<bool> loader_started{false}, parent_started{false},
      child_started{false};
  // All three threads exist before LoadLibrary begins, and both resolvers
  // signal that they are running before the loader is released. A thread
  // created before the load can still be blocked at thread startup if it
  // has not been scheduled when the Windows loader lock is taken. The
  // parent resolver waits on the parent host's publication; the child
  // resolver waits on the managed load gate because the OS already loaded
  // the child as an implicit dependency but its HLE entry has no managed
  // load yet.
  std::thread loader([&] {
    if (!Wait(load_go, 30000)) return;
    loader_started = true;
    parent_result = CallHandler(parent, {});
  });
  std::thread parent_resolver([&] {
    SetEvent(parent_ready);
    if (!Wait(resolve_go, 30000)) return;
    parent_started = true;
    SetEvent(parent_entered);
    parent_proc = ProcAddress(ModuleHandle("d3d8.dll"), "HleFixtureParentHandler");
  });
  std::thread child_resolver([&] {
    SetEvent(child_ready);
    if (!Wait(resolve_go, 30000)) return;
    child_started = true;
    SetEvent(child_entered);
    child_proc =
        ProcAddress(ModuleHandle("d3d9.dll"), "HleFixtureChildHandler");
  });

  const bool parent_ready_ok = Wait(parent_ready, 15000);
  const bool child_ready_ok = Wait(child_ready, 15000);
  Check(parent_ready_ok && child_ready_ok,
        "both dependency resolvers are running before the load");
  SetEvent(load_go);
  Check(Wait(ready, 15000), "the parent companion reached its DllMain barrier");
  Check(GetModuleHandleW(L"librecomp_d3d9.dll") != nullptr,
        "the child host is loaded by the parent's import table");
  Check(!ExportRegistered("d3d8.dll", "HleFixtureParentHandler"),
        "the parent's handler is staged while it loads");
  Check(!ExportRegistered("d3d9.dll", "HleFixtureChildHandler"),
        "the dependency's handler is staged with the parent");

  SetEvent(resolve_go);
  const bool parent_entered_ok = Wait(parent_entered, 15000);
  const bool child_entered_ok = Wait(child_entered, 15000);
  Check(parent_entered_ok && child_entered_ok,
        "both dependency resolvers entered GetProcAddress");
  const bool parent_waiting =
      WaitFor([&] { return CompanionWaiters("d3d8.dll") >= 1; });
  const bool gate_waiting =
      WaitFor([&] { return CompanionLoadGateWaiters() >= 1; });
  if (!parent_waiting || !gate_waiting) {
    std::fprintf(stderr,
                 "FAIL: dependency resolvers did not wait (parent=%d child=%d "
                 "parent_waiters=%zu gate=%zu parent_reg=%d child_reg=%d)\n",
                 parent_entered_ok ? 1 : 0, child_entered_ok ? 1 : 0,
                 CompanionWaiters("d3d8.dll"), CompanionLoadGateWaiters(),
                 ExportRegistered("d3d8.dll", "HleFixtureParentHandler") ? 1 : 0,
                 ExportRegistered("d3d9.dll", "HleFixtureChildHandler") ? 1 : 0);
  }
  Check(parent_waiting,
        "the parent resolver waits for the parent's publication");
  Check(gate_waiting,
        "the dependency resolver waits on the managed load gate");
  Check(!ExportRegistered("d3d8.dll", "HleFixtureParentHandler"),
        "the parent's handler is still staged while both resolvers wait");
  Check(!ExportRegistered("d3d9.dll", "HleFixtureChildHandler"),
        "the dependency's handler is still staged while both resolvers wait");

  SetEvent(release);
  loader.join();
  parent_resolver.join();
  child_resolver.join();
  Check(loader_started && parent_started && child_started,
        "all dependency threads ran");
  Check(parent_result.load() == 0xD8D8, "the parent handler runs");
  Check(parent_proc.load() != 0 && parent_proc.load() == parent,
        "the concurrent parent resolver gets the parent's thunk");
  Check(child_proc.load() != 0,
        "the implicitly loaded dependency resolves after the commit");
  Check(ExportRegistered("d3d8.dll", "HleFixtureParentHandler") &&
            ExportRegistered("d3d9.dll", "HleFixtureChildHandler"),
        "both parent and dependency registrations are published");
  Check(CallHandler(parent_proc.load(), {}) == 0xD8D8,
        "the concurrently resolved parent handler runs");
  Check(CallHandler(child_proc.load(), {}) == 0xD9D9,
        "the dependency's handler runs");

  const uint64_t before = CompanionLoadRequests();
  Check(ProcAddress(ModuleHandle("d3d8.dll"), "HleFixtureParentHandler") == parent,
        "a published parent handler resolves through GetProcAddress");
  Check(ProcAddress(ModuleHandle("d3d9.dll"), "HleFixtureChildHandler") ==
            child_proc.load(),
        "a published dependency handler resolves through GetProcAddress");
  Check(CompanionLoadRequests() == before,
        "published dependency handlers never request companion loading");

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

  CloseHandle(child_entered);
  CloseHandle(parent_entered);
  CloseHandle(child_ready);
  CloseHandle(parent_ready);
  CloseHandle(resolve_go);
  CloseHandle(load_go);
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
  const uint64_t before_status = CompanionLoadRequests();
  const gaddr status = ProcAddress(module, "D3DPERF_GetStatus");
  Check(status != 0,
        "Direct3D 9 handlers from an implicit dependency resolve");
  Check(CompanionLoadRequests() == before_status,
        "an implicitly loaded dependency does not request another load");
  Check(status && CallHandler(status, {}) == 0,
        "the implicitly loaded Direct3D 9 handler runs");

  const uint64_t before_repeat = CompanionLoadRequests();
  std::vector<uint32_t> results(8, 0);
  RunThreads(8, [&](int i) {
    results[size_t(i)] = ProcAddress(module, "D3DPERF_QueryRepeatFrame");
  });
  bool same = results[0] != 0;
  for (uint32_t r : results) same = same && r == results[0];
  Check(same, "concurrent GetProcAddress calls agree on the d3d9 thunk");
  Check(CompanionLoadRequests() == before_repeat,
        "concurrent published-handler lookups never request a load");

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

// Invoke a thunk with the real guest argument layout and check stack cleanup.
uint64_t CallInput(gaddr thunk, std::initializer_list<gaddr> args) {
  recomp::Ctx c{};
  const bool x64 = recomp::g_proc->x64;
  const gaddr sp = (x64 ? recomp::kUserLo64 : 0) + kStackBase;
  if (x64) {
    recomp::Wr64(sp, 0xC0DEC0DE);
    c.rsp = sp;
    size_t i = 0;
    for (gaddr arg : args) {
      switch (i++) {
        case 0: c.rcx = arg; break;
        case 1: c.rdx = arg; break;
        case 2: c.r8 = arg; break;
        case 3: c.r9 = arg; break;
      }
    }
  } else {
    recomp::Wr32(sp, 0xC0DEC0DE);
    c.esp = uint32_t(sp);
    for (size_t i = 0; i < 4; ++i) recomp::Wr32(sp + 4 + i * 4, 0);
    size_t i = 0;
    for (gaddr arg : args) recomp::Wr32(sp + 4 + i++ * 4, uint32_t(arg));
  }
  CallThunk(c, thunk);
  Check(x64 ? c.rsp == sp + 8 : c.esp == sp + 4 + args.size() * 4,
        "XInput call preserves the guest calling convention");
  return x64 ? c.rax : c.eax;
}

void TestXInput() {
  recomp::g_proc->game.id = "hle_xinput_fixture";
  recomp::SetMainThread();
  // CTest enables the existing virtual pad in background mode.
  const gaddr base = recomp::g_proc->x64 ? recomp::kUserLo64 : 0;
  const gaddr out = base + kOutVa + 16, capture = out + 64;
  const gaddr name_va = base + kStrVa;
  const gaddr get_proc = ImportThunk("kernel32.dll", "GetProcAddress");
  if (recomp::g_proc->x64)
    Check(out > 0xFFFFFFFFull && capture > 0xFFFFFFFFull,
          "x64 XInput outputs are above 4 GiB");
  struct Entry {
    const char* dll;
    unsigned ordinal;
    const char* name;
    enum Kind { State, Vibration, Caps, Audio } kind;
  };
  const Entry entries[] = {
      {"xinput1_3.dll", 2, "XInputGetState", Entry::State},
      {"xinput1_3.dll", 3, "XInputSetState", Entry::Vibration},
      {"xinput1_3.dll", 4, "XInputGetCapabilities", Entry::Caps},
      {"xinput1_4.dll", 2, "XInputGetState", Entry::State},
      {"xinput1_4.dll", 3, "XInputSetState", Entry::Vibration},
      {"xinput1_4.dll", 4, "XInputGetCapabilities", Entry::Caps},
      {"xinput9_1_0.dll", 2, "XInputGetCapabilities", Entry::Caps},
      {"xinput9_1_0.dll", 3, "XInputGetDSoundAudioDeviceGuids", Entry::Audio},
      {"xinput9_1_0.dll", 4, "XInputGetState", Entry::State},
      {"xinput9_1_0.dll", 5, "XInputSetState", Entry::Vibration},
  };
  for (const auto& e : entries) {
    const gaddr module = ModuleHandle(e.dll);
    const std::string ordinal = "#" + std::to_string(e.ordinal);
    const gaddr ord = ProcAddress(module, ordinal);
    const gaddr named = ProcAddress(module, e.name);
    Check(ord && named, "XInput named and ordinal exports resolve");
    if (!ord || !named) continue;
    std::memcpy(recomp::GPtr(name_va), e.name, std::strlen(e.name) + 1);
    Check(CallInput(get_proc, {module, e.ordinal}) == ord,
          "guest GetProcAddress resolves the numeric ordinal");
    Check(CallInput(get_proc, {module, name_va}) == named,
          "guest GetProcAddress resolves the name");
    Check(ImportThunk(e.dll, ordinal) == ord, "static ordinal import resolves");

    auto call = [&](gaddr thunk, uint32_t index) {
      switch (e.kind) {
        case Entry::State: return CallInput(thunk, {index, out});
        case Entry::Vibration: return CallInput(thunk, {index, out});
        case Entry::Caps: return CallInput(thunk, {index, 0, out});
        case Entry::Audio: return CallInput(thunk, {index, out, capture});
      }
      return uint64_t(-1);
    };
    uint8_t first[96]{};
    for (gaddr thunk : {ord, named}) {
      // Windows: an index past slot 3 is a bad argument, not a disconnected
      // pad, and it must not touch the output.
      std::memset(recomp::GPtr(out - 8), 0xA5, sizeof first);
      Check(call(thunk, 4) == 160, "XInput index past 3 returns 160");
      for (size_t i = 0; i < sizeof first; ++i)
        Check(recomp::GPtr(out - 8)[i] == 0xA5,
              "invalid-index call leaves output untouched");

      // A valid, empty slot is ERROR_DEVICE_NOT_CONNECTED.
      std::memset(recomp::GPtr(out - 8), 0xA5, sizeof first);
      Check(call(thunk, 1) == 1167, "disconnected XInput index returns 1167");
      for (size_t i = 0; i < sizeof first; ++i)
        Check(recomp::GPtr(out - 8)[i] == 0xA5,
              "disconnected call leaves output untouched");

      // A null output is validated before the pad, as Windows does.
      auto null_call = [&] {
        switch (e.kind) {
          case Entry::State:
          case Entry::Vibration: return CallInput(thunk, {0, 0});
          case Entry::Caps: return CallInput(thunk, {0, 0, 0});
          case Entry::Audio: return CallInput(thunk, {0, 0, 0});
        }
        return uint64_t(-1);
      };
      std::memset(recomp::GPtr(out - 8), 0xA5, sizeof first);
      Check(null_call() == 160, "null XInput output returns 160");
      if (e.kind == Entry::Audio) {
        Check(CallInput(thunk, {0, out, 0}) == 160,
              "null capture GUID returns 160");
      }
      for (size_t i = 0; i < sizeof first; ++i)
        Check(recomp::GPtr(out - 8)[i] == 0xA5,
              "null-output call leaves output untouched");

      // Flags other than XINPUT_FLAG_GAMEPAD are rejected before the pad is
      // consulted, so even an empty slot returns 160.
      if (e.kind == Entry::Caps) {
        std::memset(recomp::GPtr(out - 8), 0xA5, sizeof first);
        Check(CallInput(thunk, {0, 2, out}) == 160,
              "unsupported capability flags return 160");
        Check(CallInput(thunk, {1, 2, out}) == 160,
              "bad flags lose to no connection check");
        for (size_t i = 0; i < sizeof first; ++i)
          Check(recomp::GPtr(out - 8)[i] == 0xA5,
                "bad-flags call leaves output untouched");
      }

      if (e.kind == Entry::Vibration) recomp::Wr32(out, 0);
      Check(call(thunk, 0) == 0, "connected virtual XInput pad call succeeds");
      const size_t bytes = e.kind == Entry::Caps ? 20 :
                           e.kind == Entry::Vibration ? 4 : 16;
      const uint8_t* buffer = recomp::GPtr(out - 8);
      for (size_t i = 0; i < sizeof first; ++i) {
        const bool written = (i >= 8 && i < 8 + bytes) ||
                             (e.kind == Entry::Audio && i >= 72 && i < 88);
        if (!written) Check(buffer[i] == 0xA5, "XInput output guards remain intact");
      }
      if (e.kind == Entry::Caps)
        Check(buffer[8] == 1 && buffer[9] == 1, "capabilities report gamepad type");
      if (e.kind == Entry::Audio) {
        for (size_t i = 0; i < 16; ++i)
          Check(recomp::GPtr(out)[i] == 0 && recomp::GPtr(capture)[i] == 0,
                "no emulated headset returns GUID_NULL");
      }
      if (e.kind == Entry::Vibration)
        Check(recomp::Rd32(out) == 0, "vibration input is unchanged");
      if (thunk == ord) std::memcpy(first, buffer, sizeof first);
      else Check(std::memcmp(first, buffer, sizeof first) == 0,
                 "named and ordinal calls produce identical output");
    }
  }
  Check(ProcAddress(ModuleHandle("xinput1_4.dll"), "XInputGetDSoundAudioDeviceGuids") == 0,
        "legacy DirectSound audio query is not exported by XInput 1.4");
  Check(ProcAddress(ModuleHandle("xinput9_1_0.dll"), "#6") == 0,
        "unimplemented XInput 9.1.0 ordinal stays unresolved");

  // The kernel32 wrapper turns a numeric ordinal into "#n". A missing export
  // must return NULL and set ERROR_PROC_NOT_FOUND, which writes the calling
  // thread's TEB. This fixture runs no lifted code, so bind a committed guest
  // page as the TEB of a service thread: SetLastError/GetLastError then take
  // the same CurrentThread()->teb path as a real guest thread.
  const gaddr get_last_error = ImportThunk("kernel32.dll", "GetLastError");
  recomp::Thread guest{};
  guest.tid = 0x4E21;
  guest.teb = base + kStackBase + 0xF000;
  std::promise<void> finished;
  auto done = finished.get_future();
  recomp::StartServiceThread(&guest, [&] {
    const gaddr xinput = ModuleHandle("xinput9_1_0.dll");
    Check(CallInput(get_proc, {xinput, 6}) == 0,
          "guest GetProcAddress returns NULL for a missing ordinal");
    Check(CallInput(get_last_error, {}) == 127,
          "missing ordinal sets ERROR_PROC_NOT_FOUND");
    std::strcpy(reinterpret_cast<char*>(recomp::GPtr(name_va)),
                "XInputGetKeystroke");
    Check(CallInput(get_proc, {xinput, name_va}) == 0,
          "guest GetProcAddress returns NULL for a missing name");
    Check(CallInput(get_last_error, {}) == 127,
          "missing name sets ERROR_PROC_NOT_FOUND");
    finished.set_value();
  });
  done.wait();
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
  const gaddr xinput14 = ModuleHandle("xinput1_4.dll");
  const gaddr xinput910 = ModuleHandle("xinput9_1_0.dll");
  Check(xinput14 != 0 && xinput910 != 0,
        "the XInput 1.4 and 9.1.0 module handles resolve");
  const uint64_t before_aliases = CompanionLoadRequests();
  Check(ProcAddress(xinput14, "#2") != 0 &&
            ProcAddress(xinput14, "XInputGetState") != 0,
        "XInput 1.4 handlers from the implicit dependency resolve");
  Check(ProcAddress(xinput910, "#2") != 0 &&
            ProcAddress(xinput910, "XInputGetCapabilities") != 0,
        "XInput 9.1.0 handlers from the implicit dependency resolve");
  Check(CompanionLoadRequests() == before_aliases,
        "published XInput aliases do not request a load");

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
                 "<stage|fail-load|data-fail|dep|static-fallback|modules|"
                 "real-proc|real-d3d|real-audio|real-input|xinput32|xinput64>\n");
    return 2;
  }
  const std::string scenario = argv[1];
  if (!SetupGuest(scenario == "xinput64")) return 2;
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
  else if (scenario == "modules")
    TestModules();
  else if (scenario == "real-proc")
    TestConcurrentProcAddress();
  else if (scenario == "real-d3d")
    TestRealD3D();
  else if (scenario == "real-audio")
    TestRealAudio();
  else if (scenario == "real-input")
    TestRealInput();
  else if (scenario == "xinput32" || scenario == "xinput64")
    TestXInput();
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
