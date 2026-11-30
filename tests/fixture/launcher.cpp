// Host-side launcher for the 32-bit Windows runtime fixture: runs the
// lifted fixture through the real runtime and checks its guest exit code.

#include <cstdio>
#include <utility>

#include "runtime/runtime.h"

int main(int argc, char** argv) {
  if (argc != 2) {
    std::fprintf(stderr, "usage: runtime_fixture_launcher <fixture.exe>\n");
    return 2;
  }
  recomp::GameConfig game;
  game.id = "fixture";
  game.guest_dir = "C:\\fixture";
  game.exe_name = "fixture.exe";
  // A launcher-provided pagefile mapping the fixture opens by name; the
  // `mapping` fixture checks its bytes.
  recomp::GameConfig::SharedMemory shared;
  shared.name = "-=[fixture-shared]=-";
  shared.data.assign({'S', 'E', 'E', 'D'});
  game.shared_memory.push_back(std::move(shared));
  const int code = recomp::RunProcess(game, argv[1], ".", "");
  std::printf("fixture exit code: %d\n", code);
  return code == 42 ? 0 : 1;
}
