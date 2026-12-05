#include "runtime/runtime.h"

#include <filesystem>

int main(int argc, char** argv) {
  if (argc != 2) return 2;
  const std::filesystem::path image = argv[1];
  recomp::GameConfig config;
  config.id = "fault_modules";
  config.guest_dir = "C:\\fault_modules";
  config.exe_name = image.filename().string();
  config.lifted_dlls.push_back({"fault_module.dll"});
  return recomp::RunProcess(config, argv[1], image.parent_path().string(), "") == 42 ? 0 : 1;
}
