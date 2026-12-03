// winmm: the MCI command interface and joystick configuration.
//
// This runtime has no MCI multimedia devices (no CD audio, wave device or
// sequencer): opening one reports MCIERR_DEVICE_NOT_INSTALLED, exactly as
// Windows does on a machine without the driver, and commands addressed to
// a device that was never opened report MCIERR_INVALID_DEVICE_ID. "close
// all" succeeds, as it does when there is nothing to close. The joystick
// configuration change is a no-op: input comes from SDL, whose controller
// database needs no re-read.

#include <algorithm>
#include <cctype>
#include <cstring>
#include <string>

#include "runtime/hle/hle.h"
#include "runtime/hle/win32.h"
#include "runtime/log.h"

namespace recomp::hle {
namespace {

using namespace win32;

constexpr uint32_t kMciErrBase = 256;
constexpr uint32_t kMciErrInvalidDeviceId = kMciErrBase + 1;
constexpr uint32_t kMciErrUnrecognizedCommand = kMciErrBase + 5;
constexpr uint32_t kMciErrInvalidDeviceName = kMciErrBase + 7;
constexpr uint32_t kMciErrMissingCommandString = kMciErrBase + 11;
constexpr uint32_t kMciErrUnsupportedFunction = kMciErrBase + 18;
constexpr uint32_t kMciErrDeviceNotInstalled = kMciErrBase + 50;

const char* MciMessage(uint32_t code) {
  switch (code) {
    case 0: return "The specified command was carried out.";
    case kMciErrInvalidDeviceId: return "The specified device identifier is out of range.";
    case kMciErrUnrecognizedCommand: return "Unrecognized command.";
    case kMciErrInvalidDeviceName: return "The specified device name is invalid.";
    case kMciErrMissingCommandString: return "Missing command string.";
    case kMciErrUnsupportedFunction: return "The function is not supported.";
    case kMciErrDeviceNotInstalled: return "The device is not installed.";
    default: return "Unknown multimedia system error.";
  }
}

bool MciMessageKnown(uint32_t code) {
  return code == 0 || code == kMciErrInvalidDeviceId ||
         code == kMciErrUnrecognizedCommand || code == kMciErrInvalidDeviceName ||
         code == kMciErrMissingCommandString || code == kMciErrUnsupportedFunction ||
         code == kMciErrDeviceNotInstalled;
}

std::string Trim(const std::string& s) {
  const size_t first = s.find_first_not_of(" \t\r\n");
  if (first == std::string::npos) return {};
  return s.substr(first, s.find_last_not_of(" \t\r\n") - first + 1);
}

std::string FirstWord(std::string* rest) {
  *rest = Trim(*rest);
  const size_t space = rest->find_first_of(" \t");
  std::string word = Lower(rest->substr(0, space));
  *rest = space == std::string::npos ? "" : Trim(rest->substr(space + 1));
  return word;
}

void PutCounted(uint32_t buffer, uint32_t capacity, const std::string& text) {
  if (!buffer || !capacity) return;
  const size_t n = std::min<size_t>(text.size(), capacity - 1);
  if (n) std::memcpy(GPtr(buffer), text.data(), n);
  *GPtr(buffer + n) = 0;
}

uint32_t MciSend(const std::string& command, uint32_t ret, uint32_t cap) {
  std::string rest = command;
  const std::string verb = FirstWord(&rest);
  uint32_t result;
  if (verb.empty()) {
    result = kMciErrMissingCommandString;
  } else if (verb == "close") {
    // Closing an unopened device by name is an invalid device id; "all"
    // is always valid.
    result = rest.empty() || Lower(rest) == "all" ? 0 : kMciErrInvalidDeviceId;
  } else if (verb == "open") {
    result = kMciErrDeviceNotInstalled;
  } else if (verb == "sysinfo") {
    // No install name or extension list: answer an empty string.
    result = 0;
  } else if (verb == "play" || verb == "pause" || verb == "resume" || verb == "stop" ||
             verb == "seek" || verb == "set" || verb == "status" || verb == "record" ||
             verb == "save" || verb == "info" || verb == "capability" || verb == "cue" ||
             verb == "step" || verb == "where" || verb == "update" ||
             verb == "configure") {
    result = kMciErrInvalidDeviceId;
  } else {
    result = kMciErrUnrecognizedCommand;
  }
  if (ret && cap) PutCounted(ret, cap, "");
  return result;
}

}  // namespace

HLE("winmm.dll", mciSendStringA, 4) {
  return MciSend(Arg(c, 0) ? GStr(Arg(c, 0)) : "", Arg(c, 1), Arg(c, 2));
}
HLE("winmm.dll", mciSendStringW, 4) {
  // The command words are ASCII; a W command is converted to narrow form
  // for the same parser.
  return MciSend(Arg(c, 0) ? Narrow(GWStr(Arg(c, 0))) : "", Arg(c, 1), Arg(c, 2));
}

HLE("winmm.dll", mciGetErrorStringA, 3) {
  const uint32_t code = Arg(c, 0), buffer = Arg(c, 1), capacity = Arg(c, 2);
  const char* message = MciMessage(code);
  PutCounted(buffer, capacity, message);
  return MciMessageKnown(code) ? 1 : 0;
}

HLE("winmm.dll", mciGetErrorStringW, 3) {
  const uint32_t code = Arg(c, 0), buffer = Arg(c, 1), capacity = Arg(c, 2);
  const std::u16string text = Widen(MciMessage(code));
  if (buffer && capacity) {
    const size_t n = std::min<size_t>(text.size(), capacity - 1);
    for (size_t i = 0; i < n; i++) Wr16(buffer + 2 * gaddr(i), text[i]);
    Wr16(buffer + 2 * gaddr(n), 0);
  }
  return MciMessageKnown(code) ? 1 : 0;
}

// joyConfigChanged(dwFlags): SDL reads its controller mappings directly;
// there is no cached configuration to reload.
HLE("winmm.dll", joyConfigChanged, 1) { return Arg(c, 0) ? 165 : 0; }  // JOYERR_PARMS

}  // namespace recomp::hle
