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
//   legacy    the old-DirectX surface: DirectDrawCreate and old-IID
//             QueryInterface, clipper and palette objects, caller-sized
//             DDSURFACEDESC, SetSurfaceDesc/GetDDInterface, plus the
//             realloc/global, MCI, OEM conversion and accelerator paths.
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
#include <filesystem>
#include <fstream>
#include <tuple>
#include <functional>
#include <future>
#include <string>
#include <thread>
#include <vector>

#include "runtime/hle/com.h"
#include "runtime/hle/hle.h"
#include "runtime/hle/kernel32_state.h"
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

bool SetupGuest(bool x64 = false, bool kernel_state = false) {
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
  if (kernel_state) {
    // The DirectDraw handlers allocate surfaces and COM objects from the
    // process heap. Set up the allocator and PEB the way RunProcess does;
    // the fixture's stack and scratch pages sit below the VM allocator's
    // floor so the process heap cannot overlap them.
    if (!recomp::g_proc->mem.Commit(base + 0x20000, 0x10000, Prot::RW)) {
      std::fprintf(stderr, "FAIL: cannot commit legacy scratch pages\n");
      return false;
    }
    if (x64) {
      recomp::g_proc->vm.Init(&recomp::g_proc->mem, recomp::kUserLo64,
                              recomp::kTebLo64);
      if (!recomp::g_proc->mem.Commit(recomp::kPebVa64, 0x1000, Prot::RW))
        return false;
    } else {
      recomp::g_proc->vm.Init(&recomp::g_proc->mem, 0x00030000, recomp::kThunkBase);
      if (!recomp::g_proc->mem.Commit(recomp::kPebVa, 0x1000, Prot::RW))
        return false;
    }
    recomp::InitKernel32State();
  }
  return true;
}

void WriteGuid(gaddr va, const recomp::guest::GUID& guid) {
  std::memcpy(recomp::GPtr(va), &guid, sizeof guid);
}

// Calls a resolved thunk as a 32-bit guest would. Every thread uses its own
// stack slot; the handler's stdcall pop is irrelevant after the call.
uint32_t CallHandler(gaddr thunk, const std::vector<uint32_t>& args,
                     int slot = 0) {
  recomp::Ctx c{};
  const uint32_t sp = uint32_t(kStackBase) + uint32_t(slot % 16) * 0x100;
  recomp::Wr32(sp, 0xC0DEC0DE);
  for (size_t i = 0; i < args.size(); i++)
    recomp::Wr32(sp + 4 + 4 * uint32_t(i), args[i]);
  c.esp = sp;
  CallThunk(c, thunk);
  return c.eax;
}

uint32_t CallHandler(gaddr thunk, std::initializer_list<uint32_t> args,
                     int slot = 0) {
  return CallHandler(thunk, std::vector<uint32_t>(args), slot);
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

// ---- legacy DirectDraw and Win32 compatibility ----------------------------

uint32_t LegacyCall(const char* dll, const char* name,
                    std::initializer_list<uint32_t> args) {
  const uint32_t thunk = ProcAddress(ModuleHandle(dll), name);
  if (!thunk) {
    std::fprintf(stderr, "legacy: %s!%s did not resolve\n", dll, name);
    ++g_failures;
    return 0xDEADBEEF;
  }
  return CallHandler(thunk, args);
}

// A COM method call: read the object's vtable, then dispatch the thunk at
// `index` with `this` first.
uint32_t LegacyMethod(uint32_t object, uint32_t index,
                      std::initializer_list<uint32_t> args) {
  const uint32_t vtable = recomp::Rd32(object);
  const uint32_t thunk = recomp::Rd32(vtable + 4 * index);
  std::vector<uint32_t> all{object};
  all.insert(all.end(), args.begin(), args.end());
  return CallHandler(thunk, all);
}

void TestProfile() {
  using recomp::Rd32;
  using recomp::Wr32;

  constexpr recomp::gaddr kScratch = 0x20000;
  constexpr recomp::gaddr kOut = kScratch + 0x100;
  constexpr recomp::gaddr kSection = kScratch + 0x200;
  constexpr recomp::gaddr kKey = kScratch + 0x240;
  constexpr recomp::gaddr kDefault = kScratch + 0x280;
  constexpr recomp::gaddr kBuffer = kScratch + 0x300;

  recomp::g_proc->game.id = "hle_runtime_fixture_profile";
  std::error_code ec;
  recomp::MakeDirs(recomp::DataDir() + "/drive_c/WINDOWS");
  {
    std::ofstream ini(recomp::DataDir() + "/drive_c/WINDOWS/win.ini");
    ini << "[HleFixture]\nKey=value\n";
  }

  recomp::Thread* t = recomp::CreateGuestThread(0);
  std::promise<void> done;
  std::future<void> finished = done.get_future();
  recomp::StartServiceThread(t, [&] {
    WriteStr(kSection, "HleFixture");
    WriteStr(kKey, "Key");
    WriteStr(kDefault, "fallback");
    Check(LegacyCall("kernel32.dll", "GetProfileStringA",
                     {kSection, kKey, kDefault, kBuffer, 64}) == 5 &&
              std::strcmp(reinterpret_cast<const char*>(recomp::GPtr(kBuffer)),
                          "value") == 0,
          "GetProfileStringA reads win.ini");
    WriteStr(kKey, "Missing");
    Check(LegacyCall("kernel32.dll", "GetProfileStringA",
                     {kSection, kKey, kDefault, kBuffer, 64}) == 8 &&
              std::strcmp(reinterpret_cast<const char*>(recomp::GPtr(kBuffer)),
                          "fallback") == 0,
          "GetProfileStringA returns the default when the key is absent");
    Check(LegacyCall("kernel32.dll", "GetLastError", {}) == 2,
          "a missing profile key reports ERROR_FILE_NOT_FOUND");

    WriteStr(kBuffer, "source");
    Wr32(kOut, 99);
    Check(LegacyCall("kernel32.dll", "ReadProcessMemory",
                     {0xFFFFFFFF, 0x50000000, kScratch + 0x800, 8, kOut}) == 0 &&
              Rd32(kOut) == 0,
          "ReadProcessMemory fails on an inaccessible address");
    Check(LegacyCall("kernel32.dll", "GetLastError", {}) == 299,
          "a partial read reports ERROR_PARTIAL_COPY");
    Wr32(kOut, 99);
    Check(LegacyCall("kernel32.dll", "ReadProcessMemory",
                     {0, kBuffer, kScratch + 0x800, 4, kOut}) == 0,
          "ReadProcessMemory rejects a foreign process handle");
    Check(LegacyCall("kernel32.dll", "GetLastError", {}) == 6,
          "a foreign process handle reports ERROR_INVALID_HANDLE");
    done.set_value();
  });
  finished.wait();
  std::filesystem::remove_all(recomp::DataDir(), ec);
}

void TestRegistry() {
  using recomp::Rd32;
  using recomp::Wr32;
  using recomp::GPtr;

  constexpr recomp::gaddr kScratch = 0x20000;
  constexpr recomp::gaddr kOut = kScratch + 0x100;
  constexpr recomp::gaddr kSize = kScratch + 0x140;
  constexpr recomp::gaddr kType = kScratch + 0x180;
  constexpr recomp::gaddr kData = kScratch + 0x200;
  constexpr recomp::gaddr kName = kScratch + 0x400;
  constexpr uint32_t kHkeyLocalMachine = 0x80000002;

  recomp::g_proc->game.id = "hle_runtime_fixture_registry";
  recomp::g_proc->game.registry = {
      {"HKLM\\Software\\LegacyFixture", "Text", "seeded"},
      recomp::GameConfig::RegistryString::Dword(
          "HKLM\\Software\\LegacyFixture", "Number", 0x12345678),
      recomp::GameConfig::RegistryString::Binary(
          "HKLM\\Software\\LegacyFixture", "Bytes", {0x00, 0x7F, 0x80, 0xFF}),
  };
  std::error_code ec;
  std::filesystem::remove_all(recomp::DataDir(), ec);

  auto query = [&](uint32_t key, const char* name, uint32_t type, uint32_t size) {
    WriteStr(kData, name);
    Wr32(kSize, size);
    const uint32_t r = LegacyCall("advapi32.dll", "RegQueryValueExA",
                                  {key, kData, 0, kType, kOut, kSize});
    return std::make_tuple(r, Rd32(kType), Rd32(kSize));
  };

  const uint32_t hkey = [&] {
    WriteStr(kData, "Software\\LegacyFixture");
    Wr32(kOut, 0);
    Check(LegacyCall("advapi32.dll", "RegOpenKeyExA",
                     {kHkeyLocalMachine, kData, 0, 0x20019, kOut}) == 0,
          "RegOpenKeyExA opens the seeded key");
    return Rd32(kOut);
  }();

  auto [r1, t1, s1] = query(hkey, "Text", 0, 16);
  Check(r1 == 0 && t1 == 1 && s1 == 7 &&
            std::strcmp(reinterpret_cast<const char*>(GPtr(kOut)), "seeded") == 0,
        "a seeded REG_SZ value round-trips");
  auto [r2, t2, s2] = query(hkey, "Number", 0, 8);
  Check(r2 == 0 && t2 == 4 && s2 == 4 && Rd32(kOut) == 0x12345678,
        "a seeded REG_DWORD value round-trips");
  auto [r3, t3, s3] = query(hkey, "Bytes", 0, 8);
  Check(r3 == 0 && t3 == 3 && s3 == 4 &&
            std::memcmp(GPtr(kOut), "\x00\x7F\x80\xFF", 4) == 0,
        "a seeded REG_BINARY value round-trips");

  // Create two children, enumerate them, then delete bottom-up.
  auto create = [&](const char* sub) {
    WriteStr(kData, sub);
    Wr32(kOut, 0);
    Check(LegacyCall("advapi32.dll", "RegCreateKeyA", {hkey, kData, kOut}) == 0,
          "RegCreateKeyA creates a child");
    return Rd32(kOut);
  };
  const uint32_t child_a = create("ChildA");
  create("ChildB");
  Check(LegacyCall("advapi32.dll", "RegEnumKeyA", {hkey, 0, kName, 64}) == 0,
        "RegEnumKeyA returns the first child");
  Check(std::strcmp(reinterpret_cast<const char*>(GPtr(kName)), "childa") == 0,
        "RegEnumKeyA returns a child name");
  Check(LegacyCall("advapi32.dll", "RegEnumKeyA", {hkey, 1, kName, 64}) == 0 &&
            std::strcmp(reinterpret_cast<const char*>(GPtr(kName)), "childb") == 0,
        "RegEnumKeyA returns the second child");
  Check(LegacyCall("advapi32.dll", "RegEnumKeyA", {hkey, 2, kName, 64}) == 259,
        "RegEnumKeyA ends with ERROR_NO_MORE_ITEMS");
  WriteStr(kData, "Software\\LegacyFixture");
  Check(LegacyCall("advapi32.dll", "RegDeleteKeyA",
                   {kHkeyLocalMachine, kData}) == 5,
        "RegDeleteKeyA refuses a key with subkeys");
  WriteStr(kData, "ChildA");
  Check(LegacyCall("advapi32.dll", "RegDeleteKeyA", {hkey, kData}) == 0,
        "RegDeleteKeyA deletes a leaf");
  Check(LegacyCall("advapi32.dll", "RegDeleteKeyA", {hkey, 0}) == 87,
        "RegDeleteKeyA rejects a null subkey");
  Check(LegacyCall("advapi32.dll", "RegFlushKey", {hkey}) == 0,
        "RegFlushKey succeeds");
  Check(LegacyCall("advapi32.dll", "RegCloseKey", {hkey}) == 0, "RegCloseKey closes");
  Check(LegacyCall("advapi32.dll", "RegCloseKey", {child_a}) == 0,
        "RegCloseKey closes a child handle");

  std::filesystem::remove_all(recomp::DataDir(), ec);
}

void TestLegacy() {
  using recomp::Rd32;
  using recomp::Wr8;
  using recomp::Wr16;
  using recomp::Wr32;
  using recomp::GPtr;
  using recomp::guest::DDSURFACEDESC2;
  using recomp::guest::DDPIXELFORMAT;
  using recomp::guest::GUID;

  constexpr recomp::gaddr kScratch = 0x20000;
  constexpr recomp::gaddr kOut = kScratch + 0x100;
  constexpr recomp::gaddr kOut2 = kScratch + 0x140;
  constexpr recomp::gaddr kGuid = kScratch + 0x180;
  constexpr recomp::gaddr kDesc = kScratch + 0x200;
  constexpr recomp::gaddr kDesc2 = kScratch + 0x300;
  constexpr recomp::gaddr kDesc3 = kScratch + 0x400;
  constexpr recomp::gaddr kDescOut = kScratch + 0x500;
  constexpr recomp::gaddr kRectOut = kScratch + 0x700;
  constexpr recomp::gaddr kRgn = kScratch + 0x800;
  constexpr recomp::gaddr kRgnOut = kScratch + 0x900;
  constexpr recomp::gaddr kColors = kScratch + 0x1000;
  constexpr recomp::gaddr kBuf = kScratch + 0x2000;
  constexpr recomp::gaddr kMem = kScratch + 0x2400;
  constexpr recomp::gaddr kStr = kScratch + 0x2800;
  constexpr recomp::gaddr kStr2 = kScratch + 0x2900;
  constexpr recomp::gaddr kAccel = kScratch + 0x2A00;
  constexpr recomp::gaddr kDdbltfx = kScratch + 0x2B00;
  constexpr recomp::gaddr kDeviceId = kScratch + 0x3000;
  constexpr recomp::gaddr kDiOut = kScratch + 0x3400;
  constexpr recomp::gaddr kDiGuid = kScratch + 0x3440;
  constexpr recomp::gaddr kDiDeviceOut = kScratch + 0x3480;
  constexpr recomp::gaddr kDiObjectInfo = kScratch + 0x3500;

  const GUID iid_dd2 = {0xB3A6F3E0, 0x2B43, 0x11CF,
                        {0xA2, 0xDE, 0x00, 0xAA, 0x00, 0xB9, 0x33, 0x56}};
  const GUID iid_dd4 = {0x9c59509a, 0x39bd, 0x11d1,
                        {0x8c, 0x4a, 0x00, 0xc0, 0x4f, 0xd9, 0x30, 0xc5}};
  const GUID iid_unknown = {0x00000000, 0x0000, 0x0000,
                            {0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46}};
  const GUID iid_dinput8 = {0xBF798030, 0x483A, 0x4DA2,
                            {0xAA, 0x99, 0x5D, 0x64, 0xED, 0x36, 0x97, 0x00}};
  const GUID pad_guid = {0x9A6F1D20, 0xD5A0, 0x11CF,
                         {0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00}};
  const GUID iid_dds7 = {0x06675a80, 0x3b9b, 0x11d2,
                         {0xb9, 0x2f, 0x00, 0x60, 0x97, 0x97, 0xea, 0x5b}};
  const GUID iid_clipper = {0x6C14DB85, 0xA733, 0x11CE,
                            {0xA5, 0x21, 0x00, 0x20, 0xAF, 0x0B, 0xE5, 0x60}};
  const GUID iid_palette = {0x6C14DB84, 0xA733, 0x11CE,
                            {0xA5, 0x21, 0x00, 0x20, 0xAF, 0x0B, 0xE5, 0x60}};

  // DirectDrawCreate + old-interface QueryInterface.
  Check(LegacyCall("ddraw.dll", "DirectDrawCreate", {0, kOut, 0}) == 0,
        "DirectDrawCreate succeeds");
  const uint32_t dd = Rd32(kOut);
  Check(dd != 0, "DirectDrawCreate returns an object");
  WriteGuid(kGuid, iid_dd2);
  Check(LegacyMethod(dd, 0, {kGuid, kOut2}) == 0 && Rd32(kOut2) == dd,
        "IDirectDraw2 QueryInterface returns the same object");
  (void)LegacyMethod(dd, 2, {});  // the interface reference

  // IDirectDraw4::GetDeviceIdentifier fills the 1064-byte
  // DDDEVICEIDENTIFIER; IDirectDraw7 fills DDDEVICEIDENTIFIER2 (1072).
  // The old interface must not write the extra dwWHQLLevel word.
  WriteGuid(kGuid, iid_dd4);
  Check(LegacyMethod(dd, 0, {kGuid, kOut2}) == 0 && Rd32(kOut2) != 0,
        "IDirectDraw4 QueryInterface returns a facade");
  const uint32_t dd4 = Rd32(kOut2);
  std::memset(GPtr(kDeviceId), 0xA5, 1080);
  Check(LegacyMethod(dd4, 27, {kDeviceId, 0}) == 0 &&
            std::strcmp(reinterpret_cast<const char*>(GPtr(kDeviceId)),
                        "nv4_disp.dll") == 0 &&
            Rd32(kDeviceId + 1032) == 0x10DE,
        "IDirectDraw4 GetDeviceIdentifier fills DDDEVICEIDENTIFIER");
  Check(recomp::Rd8(kDeviceId + 1064) == 0xA5 &&
            recomp::Rd8(kDeviceId + 1079) == 0xA5,
        "IDirectDraw4 GetDeviceIdentifier leaves bytes past 1064 alone");
  Check(LegacyMethod(dd4, 27, {kDeviceId, 1}) == 0 &&
            recomp::Rd8(kDeviceId + 1064) == 0xA5,
        "IDirectDraw4 supports DDGDI_GETHOSTIDENTIFIER without widening the result");
  WriteGuid(kGuid, iid_dd4);
  Check(LegacyMethod(dd, 0, {kGuid, kOut2}) == 0 && Rd32(kOut2) == dd4,
        "repeated IDirectDraw4 QueryInterface returns the same facade");
  (void)LegacyMethod(dd4, 2, {});  // the second facade reference
  WriteGuid(kGuid, iid_unknown);
  Check(LegacyMethod(dd4, 0, {kGuid, kOut}) == 0 && Rd32(kOut) == dd,
        "a DirectDraw 4 facade shares the canonical IUnknown identity");
  (void)LegacyMethod(dd, 2, {});   // the IUnknown reference
  (void)LegacyMethod(dd4, 2, {});  // the facade reference

  WriteGuid(kGuid, iid_dd4);
  const uint32_t query = Rd32(Rd32(dd));
  constexpr int kQueryThreads = 8;
  std::barrier query_barrier(kQueryThreads);
  uint32_t aliases[kQueryThreads]{};
  uint32_t results[kQueryThreads]{};
  RunThreads(kQueryThreads, [&](int slot) {
    const uint32_t out = uint32_t(kBuf) + 4 * slot;
    query_barrier.arrive_and_wait();
    results[slot] = CallHandler(query, {dd, uint32_t(kGuid), out}, slot);
    aliases[slot] = Rd32(out);
  });
  for (int i = 0; i < kQueryThreads; ++i) {
    Check(results[i] == 0 && aliases[i] && aliases[i] == aliases[0],
          "concurrent QueryInterface calls share a single facade");
    if (aliases[i]) (void)LegacyMethod(aliases[i], 2, {});
  }

  std::memset(GPtr(kDeviceId), 0xA5, 1080);
  Check(LegacyMethod(dd, 27, {kDeviceId, 0}) == 0 &&
            Rd32(kDeviceId + 1064) == 1,
        "IDirectDraw7 GetDeviceIdentifier writes dwWHQLLevel");
  Check(recomp::Rd8(kDeviceId + 1072) == 0xA5,
        "IDirectDraw7 GetDeviceIdentifier leaves bytes past 1072 alone");
  Check(LegacyMethod(dd, 27, {0, 0}) == 0x80070057 &&
            LegacyMethod(dd, 27, {kDeviceId, 2}) == 0x80070057,
        "GetDeviceIdentifier rejects a null output or unknown flag bits");
  Check(LegacyMethod(dd, 27, {kDeviceId, 1}) == 0 &&
            Rd32(kDeviceId + 1064) == 1,
        "IDirectDraw7 supports DDGDI_GETHOSTIDENTIFIER");

  WriteGuid(kGuid, iid_dds7);
  Check(LegacyMethod(dd, 0, {kGuid, kOut2}) == 0x80004002 &&
            Rd32(kOut2) == 0,
        "a DirectDraw object does not answer a surface IID");

  Check(LegacyCall("ddraw.dll", "DirectDrawEnumerateA", {0, 0}) ==
            0x80070057,
        "DirectDrawEnumerateA rejects a null callback");

  // Clipper: create, initialize, set a one-rectangle list, read it back
  // and enforce the window/ list exclusivity.
  Check(LegacyMethod(dd, 4, {0, kOut2, 0}) == 0, "CreateClipper succeeds");
  const uint32_t clipper = Rd32(kOut2);
  Check(clipper != 0, "CreateClipper returns an object");
  WriteGuid(kGuid, iid_clipper);
  Check(LegacyMethod(clipper, 0, {kGuid, kOut}) == 0 && Rd32(kOut) == clipper,
        "IDirectDrawClipper QueryInterface returns the same object");
  (void)LegacyMethod(clipper, 2, {});  // the interface reference
  Check(LegacyMethod(clipper, 5, {dd, 0}) == 0, "clipper Initialize succeeds");
  Check(LegacyMethod(clipper, 5, {dd, 0}) == 0x88760005,
        "a second clipper Initialize is already initialized");
  Wr32(kRgn, 48);
  Wr32(kRgn + 4, 1);   // RDH_RECTANGLES
  Wr32(kRgn + 8, 1);   // nCount
  Wr32(kRgn + 12, 16);
  Wr32(kRgn + 16, 10);
  Wr32(kRgn + 20, 20);
  Wr32(kRgn + 24, 30);
  Wr32(kRgn + 28, 40);
  Wr32(kRgn + 32, 10);
  Wr32(kRgn + 36, 20);
  Wr32(kRgn + 40, 30);
  Wr32(kRgn + 44, 40);
  Check(LegacyMethod(clipper, 7, {kRgn, 0}) == 0, "SetClipList accepts RGNDATA");
  Check(LegacyMethod(clipper, 6, {kOut}) == 0 && Rd32(kOut) == 1,
        "IsClipListChanged reports the new list");
  Check(LegacyMethod(clipper, 6, {kOut}) == 0 && Rd32(kOut) == 0,
        "IsClipListChanged clears its flag");
  Wr32(kOut, 48);
  Check(LegacyMethod(clipper, 3, {kRectOut, kRgnOut, kOut}) == 0,
        "GetClipList fills a large enough RGNDATA");
  Check(Rd32(kRgnOut + 8) == 1 && Rd32(kRgnOut + 32) == 10 &&
            Rd32(kRgnOut + 44) == 40 && Rd32(kRectOut + 8) == 30,
        "GetClipList returns the stored rectangle and bound");
  Wr32(kOut, 16);
  Check(LegacyMethod(clipper, 3, {0, 0, kOut}) == 0 && Rd32(kOut) == 48,
        "GetClipList reports the required size for a null buffer");
  Wr32(kOut, 16);
  Check(LegacyMethod(clipper, 3, {0, kRgnOut, kOut}) == 0x88760236,
        "GetClipList reports a too-small buffer");
  Check(LegacyMethod(clipper, 8, {0, 0x1234}) == 0, "SetHWnd accepts a window");
  Check(LegacyMethod(clipper, 4, {kOut}) == 0 && Rd32(kOut) == 0x1234,
        "GetHWnd returns the window");
  Check(LegacyMethod(clipper, 7, {kRgn, 0}) == 0x88760237,
        "SetClipList refuses a window clipper");
  Check(LegacyMethod(clipper, 8, {0, 0}) == 0, "SetHWnd can clear the window");

  // A 16-bit offscreen surface: caller-sized descriptors, parent object,
  // palette attachment and external memory.
  std::memset(GPtr(kDesc), 0, sizeof(DDSURFACEDESC2));
  auto* desc = reinterpret_cast<DDSURFACEDESC2*>(GPtr(kDesc));
  desc->dwSize = sizeof *desc;
  desc->dwFlags = 0x1007;  // CAPS | HEIGHT | WIDTH | PIXELFORMAT
  desc->dwWidth = 64;
  desc->dwHeight = 32;
  desc->ddpfPixelFormat.dwSize = sizeof(DDPIXELFORMAT);
  desc->ddpfPixelFormat.dwFlags = 0x40;  // DDPF_RGB
  desc->ddpfPixelFormat.dwRGBBitCount = 16;
  desc->ddpfPixelFormat.dwRBitMask = 0xF800;
  desc->ddpfPixelFormat.dwGBitMask = 0x07E0;
  desc->ddpfPixelFormat.dwBBitMask = 0x001F;
  desc->ddsCaps.dwCaps = 0x40 | 0x800;  // OFFSCREENPLAIN | SYSTEMMEMORY
  Check(LegacyMethod(dd, 6, {kDesc, kOut2, 0}) == 0, "CreateSurface succeeds");
  const uint32_t surface = Rd32(kOut2);

  std::memset(GPtr(kDescOut), 0xA5, 128);
  Wr32(kDescOut, 108);
  Check(LegacyMethod(surface, 22, {kDescOut}) == 0,
        "GetSurfaceDesc accepts a 108-byte descriptor");
  Check(Rd32(kDescOut) == 108 && Rd32(kDescOut + 12) == 64 &&
            Rd32(kDescOut + 8) == 32,
        "GetSurfaceDesc fills the DirectX 5 layout");
  Check(recomp::Rd8(kDescOut + 108) == 0xA5,
        "GetSurfaceDesc leaves bytes past the caller's size alone");
  Wr32(kDescOut, 124);
  Check(LegacyMethod(surface, 22, {kDescOut}) == 0 && Rd32(kDescOut) == 124,
        "GetSurfaceDesc accepts the DirectX 7 layout");
  std::memset(GPtr(kDescOut), 0xA5, 160);
  Wr32(kDescOut, 0);
  Check(LegacyMethod(surface, 22, {kDescOut}) == 0 && Rd32(kDescOut) == 124 &&
            recomp::Rd8(kDescOut + 124) == 0xA5,
        "a zero dwSize fills the full structure without writing past it");
  Check(LegacyMethod(surface, 36, {kOut}) == 0 && Rd32(kOut) == dd,
        "GetDDInterface returns the creating DirectDraw object");
  (void)LegacyMethod(dd, 2, {});  // GetDDInterface's reference

  std::memset(GPtr(kDesc2), 0, sizeof(DDSURFACEDESC2));
  auto* external = reinterpret_cast<DDSURFACEDESC2*>(GPtr(kDesc2));
  external->dwSize = sizeof *external;
  external->dwFlags = 0x800 | 0x8 | 0x4 | 0x2 | 0x1000;
  external->dwWidth = 64;
  external->dwHeight = 32;
  external->lPitch = 128;
  external->lpSurface = kMem;
  external->ddpfPixelFormat = desc->ddpfPixelFormat;
  Check(LegacyMethod(surface, 39, {kDesc2, 0}) == 0,
        "SetSurfaceDesc accepts caller memory");
  std::memset(GPtr(kDesc3), 0, sizeof(DDSURFACEDESC2));
  Wr32(kDesc3, 124);
  Check(LegacyMethod(surface, 25, {0, kDesc3, 0}) == 0, "Lock succeeds");
  Check(Rd32(kDesc3 + 36) == kMem && Rd32(kDesc3 + 16) == 128,
        "Lock reports the surface-description memory and pitch");
  Check(LegacyMethod(surface, 32, {0}) == 0, "Unlock succeeds");

  // Clipping: a color fill only touches the clip rectangle's pixels.
  Check(LegacyMethod(surface, 28, {clipper}) == 0, "SetClipper attaches it");
  Check(LegacyMethod(surface, 15, {kOut}) == 0 && Rd32(kOut) == clipper,
        "GetClipper returns the attached clipper");
  (void)LegacyMethod(clipper, 2, {});  // GetClipper's reference
  Check(LegacyMethod(clipper, 7, {kRgn, 0}) == 0, "the clip list can be set again");
  std::memset(GPtr(kMem), 0, 64 * 32 * 2);
  Wr32(kDdbltfx, 100);
  Wr32(kDdbltfx + 80, 0xFFFF);  // DDBLTFX.dwFillColor
  Check(LegacyMethod(surface, 5, {0, 0, 0, 0x400, kDdbltfx}) == 0,
        "a clipped color fill succeeds");
  Check(recomp::Rd16(kMem) == 0 &&
            recomp::Rd16(kMem + 20 * 128 + 10 * 2) == 0xFFFF &&
            recomp::Rd16(kMem + 40 * 128 + 30 * 2) == 0,
        "the fill touches only the clip rectangle");

  // Palette: 256 entries initialized through CreatePalette.
  for (uint32_t i = 0; i < 256; i++) {
    recomp::Wr8(kColors + 4 * i, uint8_t(i));
    recomp::Wr8(kColors + 4 * i + 1, uint8_t(255 - i));
    recomp::Wr8(kColors + 4 * i + 2, uint8_t(i / 2));
    recomp::Wr8(kColors + 4 * i + 3, 0);
  }
  Check(LegacyMethod(dd, 5, {0x0C, kColors, kOut2, 0}) == 0,
        "CreatePalette succeeds");
  const uint32_t palette = Rd32(kOut2);
  WriteGuid(kGuid, iid_palette);
  Check(LegacyMethod(palette, 0, {kGuid, kOut}) == 0 && Rd32(kOut) == palette,
        "IDirectDrawPalette QueryInterface returns the same object");
  (void)LegacyMethod(palette, 2, {});  // the interface reference
  Check(LegacyMethod(surface, 31, {palette}) == 0, "SetPalette attaches it");
  Check(LegacyMethod(surface, 20, {kOut}) == 0 && Rd32(kOut) == palette,
        "GetPalette returns the attached palette");
  (void)LegacyMethod(palette, 2, {});  // GetPalette's reference
  Check(LegacyMethod(palette, 4, {0, kBuf}) == 0 &&
            recomp::Rd8(kBuf) == 0 && recomp::Rd8(kBuf + 4) == 1 &&
            recomp::Rd8(kBuf + 4 * 255) == 255,
        "GetEntries returns the palette entries");
  Check(LegacyMethod(palette, 3, {kOut}) == 0 && Rd32(kOut) == 0x0C,
        "GetCaps returns the palette flags");
  Check(LegacyMethod(surface, 17, {kOut}) == 0x80004001,
        "GetDC fails explicitly (no GDI rasterisation)");

  // DirectInput's GetObjectInfo used to subtract 4 from a guest-supplied
  // dwSize without checking it. A zero or tiny size wrapped the copy length
  // and overwrote the guest stack.
  WriteGuid(kDiGuid, iid_dinput8);
  Wr32(kDiOut, 0);
  Check(LegacyCall("dinput8.dll", "DirectInput8Create",
                   {0, 0x0800, kDiGuid, kDiOut, 0}) == 0 &&
            Rd32(kDiOut) != 0,
        "DirectInput8Create returns an object");
  const uint32_t dinput = Rd32(kDiOut);
  WriteGuid(kDiGuid, pad_guid);
  Wr32(kDiDeviceOut, 0);
  Check(LegacyMethod(dinput, 3, {kDiGuid, kDiDeviceOut, 0}) == 0 &&
            Rd32(kDiDeviceOut) != 0,
        "DirectInput creates a virtual pad");
  const uint32_t di_device = Rd32(kDiDeviceOut);
  for (uint32_t size : {0u, 4u, 291u, 293u, 315u, 317u}) {
    Wr32(kDiObjectInfo, size);
    Check(LegacyMethod(di_device, 14, {kDiObjectInfo, 0, 1}) == 0x80070057,
          "GetObjectInfo rejects sizes other than the DX3 and full layouts");
  }
  for (uint32_t size : {292u, 316u}) {
    std::memset(GPtr(kDiObjectInfo), 0xA5, 317);
    Wr32(kDiObjectInfo, size);
    Check(LegacyMethod(di_device, 14, {kDiObjectInfo, 0, 1}) == 0 &&
              Rd32(kDiObjectInfo) == size && recomp::Rd8(kDiObjectInfo + size) == 0xA5,
          "GetObjectInfo fills the requested layout and preserves its guard byte");
  }
  Wr32(kDescOut + 12, 80);  // DIDATAFORMAT.dwDataSize for a joystick
  Check(LegacyMethod(di_device, 11, {kDescOut}) == 0 &&
            LegacyMethod(di_device, 7, {}) == 0,
        "acquire the virtual DirectInput 8 pad");
  Wr32(kOut, 1);
  Check(LegacyMethod(di_device, 10, {20, kBuf, kOut, 0}) == 0x80040207 &&
            Rd32(kOut) == 1,
        "unbuffered DirectInput 8 returns DIERR_NOTBUFFERED");
  Wr32(kDescOut + 16, 8);  // DIPROPDWORD.dwData
  Check(LegacyMethod(di_device, 8, {}) == 0 &&
            LegacyMethod(di_device, 6, {1, kDescOut}) == 0 &&
            LegacyMethod(di_device, 7, {}) == 0,
        "enable the virtual pad's event buffer");
  Check(LegacyMethod(di_device, 10, {16, kBuf, kOut, 0}) == 0x80070057 &&
            Rd32(kOut) == 1,
        "DirectInput 8 rejects the old 16-byte event layout");
  Check(LegacyMethod(di_device, 10, {20, kBuf, kOut, 0}) == 0 && Rd32(kOut) == 0,
        "DirectInput 8 accepts its 20-byte event layout");
  (void)LegacyMethod(di_device, 2, {});
  (void)LegacyMethod(dinput, 2, {});

  // Global memory and process memory.
  std::memset(GPtr(kBuf), 0x5A, 64);
  const uint32_t glob = LegacyCall("kernel32.dll", "GlobalAlloc", {0x40, 32});
  Check(glob != 0, "GlobalAlloc returns a block");
  std::memset(GPtr(glob), 0x3C, 32);
  const uint32_t glob2 =
      LegacyCall("kernel32.dll", "GlobalReAlloc", {glob, 64, 0x40});
  Check(glob2 != 0 && recomp::Rd8(glob2) == 0x3C, "GlobalReAlloc keeps the data");
  Check(LegacyCall("kernel32.dll", "GlobalFlags", {glob2}) == 0,
        "GlobalFlags reports a fixed block");
  Check(LegacyCall("kernel32.dll", "GlobalCompact", {0}) == 0,
        "GlobalCompact frees nothing");
  Check(LegacyCall("kernel32.dll", "GlobalFree", {glob2}) == 0,
        "GlobalFree succeeds");

  WriteStr(kStr, "legacy");
  Wr32(kOut, 0);
  Check(LegacyCall("kernel32.dll", "ReadProcessMemory",
                   {0xFFFFFFFF, kStr, kStr2, 7, kOut}) == 1 &&
            Rd32(kOut) == 7 &&
            std::strcmp(reinterpret_cast<const char*>(GPtr(kStr2)), "legacy") == 0,
        "ReadProcessMemory copies guest memory and reports the count");

  // MCI: no devices, so open fails and close all succeeds.
  WriteStr(kStr, "open cdaudio");
  Check(LegacyCall("winmm.dll", "mciSendStringA", {kStr, kOut2, 64, 0}) == 306,
        "mciSendStringA reports a missing device");
  WriteStr(kStr, "close all");
  Check(LegacyCall("winmm.dll", "mciSendStringA", {kStr, kOut2, 64, 0}) == 0,
        "mciSendStringA closes all successfully");
  Check(LegacyCall("winmm.dll", "mciGetErrorStringA", {306, kBuf, 128}) == 1 &&
            std::strstr(reinterpret_cast<const char*>(GPtr(kBuf)),
                        "not installed") != nullptr,
        "mciGetErrorStringA describes a missing device");
  Check(LegacyCall("winmm.dll", "joyConfigChanged", {0}) == 0,
        "joyConfigChanged accepts zero flags");
  Check(LegacyCall("winmm.dll", "joyConfigChanged", {1}) == 165,
        "joyConfigChanged rejects other flags");

  // CharToOemA: CP1252 e-acute maps to CP437 0x82.
  const uint8_t ansi[] = {'C', 'a', 'f', 0xE9, 0};
  std::memcpy(GPtr(kStr), ansi, sizeof ansi);
  Check(LegacyCall("user32.dll", "CharToOemA", {kStr, kStr2}) == 1 &&
            std::memcmp(GPtr(kStr2), "Caf\x82", 4) == 0,
        "CharToOemA converts Windows-1252 to CP437");

  Check(LegacyCall("kernel32.dll", "GetSystemDefaultLangID", {}) == 0x0409,
        "GetSystemDefaultLangID reports the configured language");

  // Accelerator table lifecycle (the runtime keeps the copy).
  Wr8(kAccel, 0x01);       // FVIRTKEY
  Wr16(kAccel + 2, 0x41);  // 'A'
  Wr16(kAccel + 4, 1);     // command id
  const uint32_t accel =
      LegacyCall("user32.dll", "CreateAcceleratorTableA", {kAccel, 1});
  Check(accel != 0, "CreateAcceleratorTableA returns a table");
  Check(LegacyCall("user32.dll", "DestroyAcceleratorTable", {accel}) == 1,
        "DestroyAcceleratorTable releases it");

  // GDI regions and the system palette.
  const uint32_t region =
      LegacyCall("gdi32.dll", "CreateRectRgn", {10, 20, 30, 40});
  Check(region != 0, "CreateRectRgn returns a region");
  Check(LegacyCall("gdi32.dll", "GetRegionData", {region, 0, 0}) == 48,
        "GetRegionData reports the RGNDATA size");
  Check(LegacyCall("gdi32.dll", "GetRegionData", {region, 48, kRgnOut}) == 48 &&
            Rd32(kRgnOut + 8) == 1 && Rd32(kRgnOut + 32) == 10 &&
            Rd32(kRgnOut + 44) == 40,
        "GetRegionData returns the stored rectangle");
  Check(LegacyCall("gdi32.dll", "DeleteObject", {region}) == 1,
        "DeleteObject releases the region");
  Check(LegacyCall("gdi32.dll", "GetSystemPaletteEntries", {0, 0, 256, kBuf}) == 256,
        "GetSystemPaletteEntries fills the system palette");
  Check(recomp::Rd8(kBuf) == 0 && recomp::Rd8(kBuf + 36) == 255 &&
            recomp::Rd8(kBuf + 37) == 0 && recomp::Rd8(kBuf + 4 * 246) == 0 &&
            recomp::Rd8(kBuf + 4 * 246 + 1) == 255 &&
            recomp::Rd8(kBuf + 4 * 255) == 128,
        "the system palette has the static colours at both ends");

  Check(LegacyCall("kernel32.dll", "FreeResource", {0}) == 0,
        "FreeResource reports success");

  // The surface owns references to its clipper, palette and DirectDraw
  // object; releasing everything also exercises those destructor paths.
  Check(LegacyMethod(surface, 2, {}) == 0, "the surface releases");
  Check(LegacyMethod(clipper, 2, {}) == 0, "the clipper releases");
  Check(LegacyMethod(palette, 2, {}) == 0, "the palette releases");
  Check(LegacyMethod(dd, 2, {}) == 0, "the DirectDraw object releases");

  // Reuse a lower guest slot for the facade so shutdown visits the owner
  // first, even though the facade is newer.
  const auto spare_slot = recomp::HeapAllocProcess(16, false);
  Check(LegacyCall("ddraw.dll", "DirectDrawCreate", {0, kOut, 0}) == 0,
        "create a canonical object for facade lifetime checks");
  const uint32_t owner = Rd32(kOut);
  recomp::HeapFreeProcess(spare_slot);
  WriteGuid(kGuid, iid_dd4);
  Check(LegacyMethod(owner, 0, {kGuid, kOut2}) == 0, "obtain a facade");
  const uint32_t facade = Rd32(kOut2);
  Check(facade < owner, "the shutdown test arranges canonical-first order");
  Check(LegacyMethod(owner, 2, {}) == 1, "the facade keeps the canonical object alive");
  WriteGuid(kGuid, iid_unknown);
  Check(LegacyMethod(facade, 0, {kGuid, kOut}) == 0 && Rd32(kOut) == owner,
        "the facade can recover IUnknown after the caller released it");
  // Leave both references live and exercise process shutdown.
  recomp::com::Shutdown();
  Check(!recomp::com::Lookup(owner) && !recomp::com::Lookup(facade),
        "shutdown retires a live canonical object and its facade");
}

int main(int argc, char** argv) {
  if (argc != 2) {
    std::fprintf(stderr,
                 "usage: hle_runtime_fixture "
                 "<stage|fail-load|data-fail|dep|static-fallback|modules|"
                 "real-proc|real-d3d|real-audio|real-input|xinput32|xinput64|"
                 "legacy|registry|profile>\n");
    return 2;
  }
  const std::string scenario = argv[1];
  if (!SetupGuest(scenario == "xinput64",
                  scenario == "legacy" || scenario == "registry" ||
                      scenario == "profile"))
    return 2;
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
  else if (scenario == "legacy")
    TestLegacy();
  else if (scenario == "registry")
    TestRegistry();
  else if (scenario == "profile")
    TestProfile();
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
