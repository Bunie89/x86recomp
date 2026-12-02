// Data-export failure companion for the HLE integration fixture, built as
// librecomp_xinput.dll (guest xinput1_3.dll). The module loads normally;
// its data export's first-use initializer throws. Every resolver of that
// export must observe the same failure, and the runtime must report it as
// a fatal error naming the export rather than leak a C++ exception through
// PE binding or GetProcAddress.

#include <cstdint>
#include <stdexcept>

#include "hle_fixture_events.h"
#include "runtime/hle/hle.h"

namespace {

uint64_t DataFailHandler(recomp::Ctx&) { return 0xDA7A; }

void InitFails(recomp::gaddr) {
  hle_fixture::SignalEvent(L"X86RECOMP_HLE_FIXTURE_ATTACH");
  throw std::runtime_error("hle fixture data initialization failed");
}

recomp::hle::Registrar data_fail_handler{"xinput1_3.dll",
                                         "HleFixtureDataFailHandler", 0,
                                         &DataFailHandler};
recomp::hle::DataExport data_fail_export{
    "xinput1_3.dll", "HleFixtureDataFailData", 16, &InitFails};

}  // namespace

extern "C" __declspec(dllexport) uint32_t HleFixtureDataMagic() {
  return 0xDA7ADA7A;
}
