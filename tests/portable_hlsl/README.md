# Portable HLSL regression suite

This small CMake project builds the shader translator and its regression tests
without building the host runtime. It is intended to make Windows shader
debugging possible before the main x64 host port is working.

From the repository root on Windows (Visual Studio developer terminal):

```powershell
cmake -S tests/portable_hlsl -B build/hlsl -A x64
cmake --build build/hlsl --config Release
ctest --test-dir build/hlsl -C Release --output-on-failure
```

Use an installed Vulkan SDK with glslangValidator on PATH (or specify
`-DGLSLANG_VALIDATOR=C:/path/to/glslangValidator.exe`). With Ninja/Clang,
omit `-A x64` and select the toolchain as appropriate. A CPU-only run can
configure with `-DRECOMP_REQUIRE_GLSLANG=OFF`; this explicitly omits shader
compiler tests if glslang is absent. A passing run does not verify GPU
rendering or the Windows guest runtime.

Built and run on Windows x64 with Visual Studio 18 (MSVC 19.52) and
glslang 15.4: all four tests pass. The earlier failures were the test
harness's `std::system` command being mangled by `cmd.exe` when the
executable path was quoted; both tests now add the outer quotes Windows
requires. This suite verifies GLSL/SPIR-V generation, not a device.

