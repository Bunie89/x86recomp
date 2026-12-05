#include <string_view>

#include "runtime/runtime.h"

namespace {
bool exercise_excluded;
bool change_return_instruction;
bool change_import_continuation;
bool change_return_jump;
bool change_multi_return_jump;
}

namespace recomp::gen {
void f_00406000(Ctx& c) {
  c.eax = exercise_excluded;
  c.ecx = uint32_t(change_import_continuation) | (uint32_t(change_return_jump) << 1) |
          (uint32_t(change_multi_return_jump) << 2);
  c.edx = change_return_instruction ? 0xCC00u : 0xC300u;
  c.esp += 4;
}

void f_00406008(Ctx& c) {
  c.eax = 7;
  c.esp += 4;
}
}  // namespace recomp::gen

int main(int argc, char** argv) {
  if (argc != 2 && argc != 3) return 2;
  if (argc == 3) {
    const std::string_view mode = argv[2];
    exercise_excluded = mode == "excluded";
    change_return_instruction = mode == "changed_bytes";
    change_import_continuation = mode == "changed_continuation";
    change_return_jump = mode == "changed_return_jump";
    change_multi_return_jump = mode == "changed_multi_return_jump";
  }
  recomp::GameConfig game;
  game.id = "scoped_fixture";
  game.guest_dir = "C:\\fixture";
  game.exe_name = "scoped.exe";
  return recomp::RunProcess(game, argv[1], ".", "") == 42 ? 0 : 1;
}
