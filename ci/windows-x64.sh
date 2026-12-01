#!/usr/bin/env bash
# Run from repository root in an MSYS2 UCRT64 shell.
set -euo pipefail
: "${MINGW_PREFIX:?Run in MSYS2 UCRT64}"
if [[ "${MSYSTEM:-}" != UCRT64 ]]; then
  echo "This script requires the UCRT64 host toolchain." >&2
  exit 2
fi
prefix="$(cygpath -m "$MINGW_PREFIX")"
i686="$(cygpath -m /mingw32/bin/i686-w64-mingw32-gcc.exe)"
[[ -f "$i686" ]] || { echo "Missing i686 guest fixture compiler" >&2; exit 2; }
# The rolling MSYS2 clang package has been observed invoking the C++
# driver even for clang.exe and .c files. Use the native UCRT GCC C
# driver; keep Clang for C++ (including the lifter and its LLVM ABI).
cc="$prefix/bin/gcc.exe"
cxx="$prefix/bin/clang++.exe"
[[ -f "$cc" && -f "$cxx" ]] || { echo "Missing host compiler" >&2; exit 2; }
"$cc" --version
"$cxx" --version
printf '#ifdef __cplusplus\n#error expected C mode\n#endif\nint main(void){return 0;}\n' | "$cc" -x c -fsyntax-only -
cmake -S . -B build/win64-ci -G Ninja \
  -DCMAKE_BUILD_TYPE=RelWithDebInfo \
  -DCMAKE_C_COMPILER="$cc" \
  -DCMAKE_CXX_COMPILER="$cxx" \
  -DRECOMP_LLVM_ROOT="$prefix" \
  -DRECOMP_GLSLANG="$prefix/bin/glslangValidator.exe" \
  -DRECOMP_I686_CC="$i686"
cmake --build build/win64-ci --parallel "${BUILD_JOBS:-2}"
ctest --test-dir build/win64-ci -C RelWithDebInfo -N
if [[ "${1:-}" == --headless ]]; then
  # A hosted runner may lack a Vulkan device or an interactive desktop.
  # These exclusions are explicit; a green hosted run is not GPU verification.
  ctest --test-dir build/win64-ci -C RelWithDebInfo --output-on-failure \
    -E '^(gpu_frame|runtime_d3d9_frame_fixture|runtime_wide_window_fixture)$' --no-tests=error
else
  ctest --test-dir build/win64-ci -C RelWithDebInfo --output-on-failure --no-tests=error
fi
