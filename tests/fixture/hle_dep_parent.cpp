// Implicit-dependency parent for the HLE integration fixture, built as
// librecomp_d3d8.dll (guest d3d8.dll) and linked against the test
// librecomp_d3d9.dll. It calls a child export, so the child really is in
// this DLL's import table; Windows loads the child first and runs its static
// initializers before this module's. The nested probe calls ProcAddress for
// the child's host while the OS loader lock is held: it must be refused
// rather than wait for an unsettled load, and the child's handler must stay
// unpublished until this module's load commits.

#include <cstdint>

#include "hle_fixture_events.h"
#include "runtime/hle/hle.h"

// Referencing a child export is what makes librecomp_d3d9.dll a load-time
// import of this DLL; linking the import library alone is not enough with
// GNU ld. Windows then runs the child's static initializers before this
// module's, which is the implicit-dependency case under test.
extern "C" __declspec(dllimport) uint32_t HleFixtureChildMagic();

namespace {

uint64_t ParentHandler(recomp::Ctx&) { return 0xD8D8; }

recomp::hle::Registrar parent_handler{"d3d8.dll", "HleFixtureParentHandler", 0,
                                      &ParentHandler};
recomp::hle::Exports parent_declared{"d3d8.dll",
                                     {"HleFixtureParentDeclared"}};

uint32_t g_child_magic = 0;
uint32_t g_nested = 0xFFFFFFFF;

// After this module's registrations: use the child, probe the still-unsettled
// dependency, then hold the load open for the fixture.
struct ParentBarrier {
  ParentBarrier() {
    g_child_magic = HleFixtureChildMagic();
    g_nested = recomp::hle::ProcAddress(recomp::hle::ModuleHandle("d3d9.dll"),
                                        "HleFixtureChildHandler");
    hle_fixture::SignalEvent(L"X86RECOMP_HLE_FIXTURE_READY2");
    hle_fixture::WaitEvent(L"X86RECOMP_HLE_FIXTURE_RELEASE2");
  }
} parent_barrier;

}  // namespace

extern "C" __declspec(dllexport) uint32_t HleFixtureNestedResult() {
  return g_nested;
}

extern "C" __declspec(dllexport) uint32_t HleFixtureChildMagicSeen() {
  return g_child_magic;
}
