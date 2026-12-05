#include "runtime/runtime.h"

int main(int argc, char** argv) {
  if (argc != 2) return 2;
  recomp::GameConfig config;
  config.id = "fault_bench";
  config.exe_name = "bench.exe";
  config.guest_dir = "C:\\fault_bench";
  return recomp::RunProcess(config, argv[1], ".", "");
}
