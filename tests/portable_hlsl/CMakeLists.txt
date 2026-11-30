cmake_minimum_required(VERSION 3.25)
project(recomp_portable_hlsl_tests LANGUAGES CXX)
enable_testing()

# Deliberately avoid the root build and its SDL, Vulkan, SoftFloat, and
# host-runtime dependencies. This is a source-level shader smoke suite.
get_filename_component(ROOT "${CMAKE_CURRENT_LIST_DIR}/../.." ABSOLUTE)
add_library(hlsl STATIC
  "${ROOT}/src/runtime/hlsl/preprocess.cpp"
  "${ROOT}/src/runtime/hlsl/parse.cpp"
  "${ROOT}/src/runtime/hlsl/check.cpp"
  "${ROOT}/src/runtime/hlsl/glsl.cpp"
  "${ROOT}/src/runtime/hlsl/hlsl.cpp"
  "${ROOT}/src/runtime/hlsl/bytecode.cpp"
  "${ROOT}/src/runtime/hlsl/capture_position.cpp")
target_compile_features(hlsl PUBLIC cxx_std_20)
target_include_directories(hlsl PUBLIC "${ROOT}/src")

foreach(name IN ITEMS hlsl_frontend hlsl_alpha_source hlsl_bytecode hlsl_capture_position)
  add_executable(${name}_test "${ROOT}/tests/${name}_test.cpp")
  target_link_libraries(${name}_test PRIVATE hlsl)
endforeach()
add_test(NAME hlsl_frontend COMMAND hlsl_frontend_test)
add_test(NAME hlsl_alpha_source COMMAND hlsl_alpha_source_test)

option(RECOMP_REQUIRE_GLSLANG "Require GLSL compiler regression tests" ON)
find_program(GLSLANG_VALIDATOR NAMES glslangValidator glslang
  HINTS "$ENV{VULKAN_SDK}/Bin" "$ENV{VULKAN_SDK}/bin")
if(GLSLANG_VALIDATOR)
  file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/bytecode" "${CMAKE_CURRENT_BINARY_DIR}/capture")
  add_test(NAME hlsl_bytecode COMMAND hlsl_bytecode_test "${GLSLANG_VALIDATOR}"
    "${ROOT}/tests/hlsl/prelude.glsl" "${CMAKE_CURRENT_BINARY_DIR}/bytecode")
  add_test(NAME hlsl_capture_position COMMAND hlsl_capture_position_test "${GLSLANG_VALIDATOR}"
    "${ROOT}/tests/hlsl/prelude.glsl" "${CMAKE_CURRENT_BINARY_DIR}/capture")
elseif(RECOMP_REQUIRE_GLSLANG)
  message(FATAL_ERROR "glslangValidator not found. Install the Vulkan SDK or set GLSLANG_VALIDATOR explicitly. For CPU-only checks, set RECOMP_REQUIRE_GLSLANG=OFF.")
else()
  message(WARNING "GLSL compilation tests disabled; frontend/alpha checks only")
endif()
