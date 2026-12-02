// Success-side Windows companion for the HLE integration fixture, built as
// librecomp_dbghelp.dll (guest dbghelp.dll). Its static initializers publish
// one of every registration kind, then block inside DllMain until the
// fixture releases the load. This is the real LoadLibraryW window in which
// nothing may be visible yet.

#include <cstdint>

#include "hle_fixture_events.h"
#include "runtime/hle/com.h"
#include "runtime/hle/hle.h"
#include "runtime/runtime.h"

namespace {

constexpr recomp::guest::GUID kClsid = {
    0x87654321, 0x4321, 0x8765, {1, 2, 3, 4, 5, 6, 7, 8}};

uint64_t StageHandler(recomp::Ctx&) { return 0x5A5A1234; }

void InitData(recomp::gaddr address) {
  recomp::Wr32(address, 0xDEADBEEF);
}

uint32_t CreateStage(uint32_t, uint32_t* out) {
  *out = 0;
  return 0;
}

recomp::hle::Registrar stage_handler{"dbghelp.dll", "HleFixtureStageExport", 0,
                                     &StageHandler};
recomp::hle::Exports stage_declared{"dbghelp.dll",
                                    {"HleFixtureStageDeclared"}};
recomp::hle::DataExport stage_data{"dbghelp.dll", "HleFixtureStageData", 16,
                                   &InitData};
recomp::com::CoClassRegistrar stage_coclass{kClsid, &CreateStage};

// Declared after every registration above: static initialization order in
// this translation unit makes the barrier the last initializer to run.
struct StageBarrier {
  StageBarrier() {
    hle_fixture::SignalEvent(L"X86RECOMP_HLE_FIXTURE_READY");
    hle_fixture::WaitEvent(L"X86RECOMP_HLE_FIXTURE_RELEASE");
  }
} stage_barrier;

}  // namespace

extern "C" __declspec(dllexport) uint32_t HleFixtureStageMagic() {
  return 0x5A5A5A5A;
}
