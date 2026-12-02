// Failure-side Windows companion for the HLE integration fixture, built as
// librecomp_opengl.dll (guest opengl32.dll). Static initializers publish a
// handler, declared export, data export and COM factory; DllMain then
// returns FALSE. LoadLibraryW must report failure and none of the staged
// registrations may survive (their function pointers would otherwise point
// into an unloaded image).

#include <cstdint>

#include "hle_fixture_events.h"
#include "runtime/hle/com.h"
#include "runtime/hle/hle.h"

namespace {

constexpr recomp::guest::GUID kClsid = {
    0x11111111, 0x2222, 0x3333, {9, 8, 7, 6, 5, 4, 3, 2}};

uint64_t FailHandler(recomp::Ctx&) { return 0xFA11; }

uint32_t CreateFail(uint32_t, uint32_t* out) {
  *out = 0;
  return 0;
}

recomp::hle::Registrar fail_handler{"opengl32.dll", "HleFixtureFailHandler", 0,
                                    &FailHandler};
recomp::hle::Exports fail_declared{"opengl32.dll",
                                   {"HleFixtureFailDeclared"}};
recomp::hle::DataExport fail_data{"opengl32.dll", "HleFixtureFailData", 8,
                                  nullptr};
recomp::com::CoClassRegistrar fail_coclass{kClsid, &CreateFail};

// The last static initializer: all registrations above are staged now.
struct FailSignal {
  FailSignal() { hle_fixture::SignalEvent(L"X86RECOMP_HLE_FIXTURE_ATTACH"); }
} fail_signal;

}  // namespace

BOOL WINAPI DllMain(HINSTANCE, DWORD reason, LPVOID) {
  if (reason == DLL_PROCESS_ATTACH) return FALSE;
  return TRUE;
}
