// Implicit-dependency child for the HLE integration fixture, built as
// librecomp_d3d9.dll (guest d3d9.dll). It is loaded by Windows as a
// dependency of librecomp_d3d8.dll; its registrations must be staged with
// the parent's load and published only when the parent's DllMain succeeds.

#include <cstdint>

#include "runtime/hle/hle.h"

namespace {

uint64_t ChildHandler(recomp::Ctx&) { return 0xD9D9; }

recomp::hle::Registrar child_handler{"d3d9.dll", "HleFixtureChildHandler", 0,
                                     &ChildHandler};

}  // namespace

extern "C" __declspec(dllexport) uint32_t HleFixtureChildMagic() {
  return 0xD9D9D9D9;
}
