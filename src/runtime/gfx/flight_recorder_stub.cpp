// The flight recorder is Metal-only (gfx/flight_recorder.h): the other
// backends have no hardware video encoder wired up. These stubs keep the
// shared window code linkable and report that no recorder is running.

#include "runtime/gfx/flight_recorder.h"

namespace recomp::gfx {

std::string FlightMark(const std::string&) { return {}; }

bool FlightRecording() { return false; }

}  // namespace recomp::gfx
