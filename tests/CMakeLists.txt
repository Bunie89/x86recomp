# Dev-only tests; nothing here ships. The EXE-derived oracle tests are
# added by the game project (recomp_add_lift_tests).

# Native D3D9 oracle: compares the state-block semantics against the system
# d3d9.dll. It needs a display and a GPU, so it is opt-in rather than part of
# the headless CI run.
option(RECOMP_NATIVE_D3D9_TESTS "Build and run the native D3D9 oracle" OFF)
if(WIN32 AND RECOMP_NATIVE_D3D9_TESTS)
  add_executable(native_d3d9_stateblock_oracle native/d3d9_stateblock_oracle.c)
  target_link_libraries(native_d3d9_stateblock_oracle PRIVATE d3d9 d3dx9 user32 gdi32)
  add_test(NAME native_d3d9_stateblock_oracle COMMAND native_d3d9_stateblock_oracle)
  set_tests_properties(native_d3d9_stateblock_oracle PROPERTIES TIMEOUT 30)
endif()

# x87_test runs the host CPU's own x87 (inline asm) next to the model from
# the same state and compares the results, so it can only exist on x86-64.
if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64)$")
  add_executable(x87_test x87_test.cpp)
  target_link_libraries(x87_test PRIVATE recomp_x87)
  add_test(NAME x87 COMMAND x87_test)
  set_tests_properties(x87 PROPERTIES TIMEOUT 300)
endif()

# x87_fast_test checks the model's integer fast paths against its own
# SoftFloat paths; portable.
add_executable(x87_fast_test x87_fast_test.cpp)
target_link_libraries(x87_fast_test PRIVATE recomp_x87)
target_compile_options(x87_fast_test PRIVATE -O2 ${RECOMP_X87_FP_FLAGS})
add_test(NAME x87_fast COMMAND x87_fast_test)
set_tests_properties(x87_fast PROPERTIES TIMEOUT 300)

# sse_host_test: the RECOMP_SSE_HOST forms in sse.h against the SSE
# model, on edge values and random bits; portable.
add_executable(sse_host_test sse_host_test.cpp)
target_link_libraries(sse_host_test PRIVATE recomp_x87)
target_compile_definitions(sse_host_test PRIVATE RECOMP_SSE_HOST)
target_compile_options(sse_host_test PRIVATE -O2 ${RECOMP_X87_FP_FLAGS})
add_test(NAME sse_host COMMAND sse_host_test)
set_tests_properties(sse_host PROPERTIES TIMEOUT 300)

# sse_rsqrt_test: RSQRTPS is the correctly rounded 1/sqrt(x), checked
# exhaustively with exact arithmetic (the host oracle cannot: CPUs differ);
# portable.
add_executable(sse_rsqrt_test sse_rsqrt_test.cpp)
target_link_libraries(sse_rsqrt_test PRIVATE recomp_x87)
target_compile_options(sse_rsqrt_test PRIVATE -O2)
add_test(NAME sse_rsqrt COMMAND sse_rsqrt_test)
set_tests_properties(sse_rsqrt PROPERTIES TIMEOUT 300)

# sse_rcp_test: RCPPS is the correctly rounded 1/x, checked exhaustively
# over one binade, by scaling over the rest, and on special operands.
add_executable(sse_rcp_test sse_rcp_test.cpp)
target_link_libraries(sse_rcp_test PRIVATE recomp_x87)
target_compile_options(sse_rcp_test PRIVATE -O2)
add_test(NAME sse_rcp COMMAND sse_rcp_test)

# digital_reverb_test: the Miles-compatible digital reverb against a hash
# of its own output recorded when it matched the original
# (recomp_add_digital_reverb_test compares with the original itself);
# portable.
add_executable(digital_reverb_test digital_reverb_test.cpp
               ${PROJECT_SOURCE_DIR}/src/runtime/audio/digital_reverb.cpp)
target_include_directories(digital_reverb_test PRIVATE ${PROJECT_SOURCE_DIR}/src)
target_compile_features(digital_reverb_test PRIVATE cxx_std_20)
target_compile_options(digital_reverb_test PRIVATE -O2 -ffp-contract=off)
add_test(NAME digital_reverb COMMAND digital_reverb_test)

# fast2d_test: Miles 6.5's sample levels and Fast 2D against a hash of
# their own output recorded when they matched the original
# (recomp_add_fast2d_test compares with the original itself); portable.
add_executable(fast2d_test fast2d_test.cpp ${PROJECT_SOURCE_DIR}/src/runtime/audio/miles65.cpp)
target_include_directories(fast2d_test PRIVATE ${PROJECT_SOURCE_DIR}/src)
target_compile_features(fast2d_test PRIVATE cxx_std_20)
target_compile_options(fast2d_test PRIVATE -O2 -ffp-contract=off)
add_test(NAME fast2d COMMAND fast2d_test)

# mixer_ring_test: the lock-free ring between the mixer thread and the
# device callback (runtime/audio/ring.h): capacity, the slot wrap, and one
# thread writing while another reads; portable.
add_executable(mixer_ring_test mixer_ring_test.cpp)
target_include_directories(mixer_ring_test PRIVATE ${PROJECT_SOURCE_DIR}/src)
target_compile_features(mixer_ring_test PRIVATE cxx_std_20)
target_compile_options(mixer_ring_test PRIVATE -O2)
target_link_libraries(mixer_ring_test PRIVATE Threads::Threads)
add_test(NAME mixer_ring COMMAND mixer_ring_test)

# surround_test: the 5.1 mix's pure parts (runtime/audio/surround.h):
# where sources land in it, the LFE fold, the speaker configuration
# reported, the way a device is rendered for; portable.
add_executable(surround_test surround_test.cpp)
target_include_directories(surround_test PRIVATE ${PROJECT_SOURCE_DIR}/src)
target_compile_features(surround_test PRIVATE cxx_std_20)
add_test(NAME surround COMMAND surround_test)

# audio_dump_test: RECOMP_AUDIO_DUMP's files written off the audio threads
# (runtime/audio/dump.h): Write does not wait for a stalled disk, frames
# arrive in order, a full ring drops and counts; portable.
add_executable(audio_dump_test audio_dump_test.cpp)
target_include_directories(audio_dump_test PRIVATE ${PROJECT_SOURCE_DIR}/src)
target_compile_features(audio_dump_test PRIVATE cxx_std_20)
target_link_libraries(audio_dump_test PRIVATE Threads::Threads)
add_test(NAME audio_dump COMMAND audio_dump_test)

if(TARGET recomp_audio)
  # mixer_bed_test: the mixer's 5.1 mix rendered offline (5.1, 7.1 and
  # stereo voices, DirectSound's pan) and its stereo mix's frames.
  add_executable(mixer_bed_test mixer_bed_test.cpp)
  target_link_libraries(mixer_bed_test PRIVATE recomp_audio)
  add_test(NAME mixer_bed COMMAND mixer_bed_test)
endif()

if(APPLE AND NOT RECOMP_IOS)
  # spatial_chain_test: what the spatial output runs between the mix and
  # the device (spatial_chain_mac.h), rendered offline without a device, for
  # each kind of output: where each channel is heard, the LFE fold, the
  # limiter, head tracking asked for on headphones only, the 5.1 as it is,
  # the folded stereo, a change of kind as it renders; and the speaker
  # layouts a device may have. Skipped where the host has no spatial mixer.
  add_executable(spatial_chain_test spatial_chain_test.cpp
                 ${PROJECT_SOURCE_DIR}/src/runtime/audio/spatial_chain_mac.cpp)
  target_include_directories(spatial_chain_test PRIVATE ${PROJECT_SOURCE_DIR}/src)
  target_compile_features(spatial_chain_test PRIVATE cxx_std_20)
  target_link_libraries(spatial_chain_test PRIVATE "-framework AudioToolbox" "-framework CoreFoundation")
  add_test(NAME spatial_chain COMMAND spatial_chain_test)
  set_tests_properties(spatial_chain PROPERTIES SKIP_RETURN_CODE 77)
endif()
# camera_vote_test: the frame's camera from the scene's draws
# (runtime/gfx/camera_vote.h): taken where two draws with different world
# matrices agree, a skinned draw's bone matrix rejected; portable.
add_executable(camera_vote_test camera_vote_test.cpp)
target_include_directories(camera_vote_test PRIVATE ${PROJECT_SOURCE_DIR}/src)
target_compile_features(camera_vote_test PRIVATE cxx_std_20)
add_test(NAME camera_vote COMMAND camera_vote_test)

# rt_light_list_test: the frame's local lights from the recording side to
# the encoding side (runtime/gfx/rt_light_list.h): each frame in flight its
# own list, none without a call, the last call winning, the cap and the
# invalid lights dropped, on one thread and on two; portable.
add_executable(rt_light_list_test rt_light_list_test.cpp)
target_include_directories(rt_light_list_test PRIVATE ${PROJECT_SOURCE_DIR}/src)
target_compile_features(rt_light_list_test PRIVATE cxx_std_20)
target_link_libraries(rt_light_list_test PRIVATE Threads::Threads)
add_test(NAME rt_light_list COMMAND rt_light_list_test)

# gl_draw_test: the GL context's vertex arrays and immediate mode against
# a reference model of GL's conversions, through a recording device;
# portable.
add_executable(gl_draw_test gl_draw_test.cpp
               ${PROJECT_SOURCE_DIR}/src/runtime/gl/context.cpp
               ${PROJECT_SOURCE_DIR}/src/runtime/gfx/format.cpp)
target_include_directories(gl_draw_test PRIVATE ${PROJECT_SOURCE_DIR}/src)
target_compile_features(gl_draw_test PRIVATE cxx_std_20)
target_compile_options(gl_draw_test PRIVATE -O2)
add_test(NAME gl_draw COMMAND gl_draw_test)

# gpu_frame: one real frame through the SDL_GPU backend (Vulkan on Windows
# and Linux, Metal on macOS): fixed-function state, a texture, present and
# readback. Skips (77) on a host without a usable GPU device.
add_executable(gpu_frame_test gpu_frame_test.cpp)
target_link_libraries(gpu_frame_test PRIVATE recomp_gfx)
add_test(NAME gpu_frame COMMAND gpu_frame_test)
set_tests_properties(gpu_frame PROPERTIES
  SKIP_RETURN_CODE 77
  TIMEOUT 60
  ENVIRONMENT_MODIFICATION
  "PATH=path_list_prepend:$<TARGET_FILE_DIR:recomp_gfx>")

# pacing_test: FramePacer's rate and that it waits without spinning;
# portable. Timing-sensitive, so it runs alone.
add_executable(pacing_test pacing_test.cpp
               ${PROJECT_SOURCE_DIR}/src/runtime/pacing.cpp
               ${PROJECT_SOURCE_DIR}/src/runtime/platform.cpp)
target_include_directories(pacing_test PRIVATE ${PROJECT_SOURCE_DIR}/src)
target_compile_features(pacing_test PRIVATE cxx_std_20)
add_test(NAME pacing COMMAND pacing_test)
set_tests_properties(pacing PROPERTIES RUN_SERIAL TRUE)

# shader_jobs_test: work done once per key (runtime/gfx/shader_jobs.h,
# shaders compiled when first drawn): run by whoever asks first, waited
# for by those who ask while it runs, run ahead on lanes, nothing queued
# done after Close; portable.
add_executable(shader_jobs_test shader_jobs_test.cpp)
target_include_directories(shader_jobs_test PRIVATE ${PROJECT_SOURCE_DIR}/src)
target_compile_features(shader_jobs_test PRIVATE cxx_std_20)
target_link_libraries(shader_jobs_test PRIVATE Threads::Threads)
add_test(NAME shader_jobs COMMAND shader_jobs_test)

# win32_text_test: UTF-8 <-> UTF-16 conversion (runtime/hle/win32.h);
# portable.
add_executable(win32_text_test win32_text_test.cpp)
target_include_directories(win32_text_test PRIVATE ${PROJECT_SOURCE_DIR}/src)
target_compile_features(win32_text_test PRIVATE cxx_std_20)
add_test(NAME win32_text COMMAND win32_text_test)

# hle_modules_test: companion load state and the handler/declared/data
# registries (runtime/hle/hle_modules.h): one load per host module, callers
# wait for registration, failed loads are remembered, re-entrant loading
# reports progress instead of deadlocking, published definitions stay
# valid, and concurrent readers/writers are synchronised; portable.
add_executable(hle_modules_test hle_modules_test.cpp)
target_include_directories(hle_modules_test PRIVATE ${PROJECT_SOURCE_DIR}/src)
target_compile_features(hle_modules_test PRIVATE cxx_std_20)
target_link_libraries(hle_modules_test PRIVATE Threads::Threads)
add_test(NAME hle_modules COMMAND hle_modules_test)
set_tests_properties(hle_modules PROPERTIES TIMEOUT 120)

if(WIN32)
  # hle_runtime_fixture: the real Windows loader, not simulated callbacks.
  # Companion DLLs are built for this test only and written to a separate
  # directory beside a copy of the fixture executable, so they never shadow
  # the production companions in bin/. Each scenario runs in a fresh
  # process:
  #   stage, fail-load, data-fail, dep, static-fallback: controlled
  #     companions that block in DllMain, fail after partial registration,
  #     throw from a data initializer, load a dependency, or are absent so a
  #     published static handler is used;
  #   modules: the unified provided-DLL table, name normalization, pseudo
  #     handle validation and the guest LoadLibrary/GetModuleHandle/
  #     GetProcAddress path (dinput8's real companion);
  #   real-proc, real-d3d, real-audio, real-input: concurrent first
  #     GetProcAddress, and the production d3d8->d3d9, bink->mss32 and
  #     dinput8->xinput companions in bin/.
  set(_hle_fixture_stage "${CMAKE_CURRENT_BINARY_DIR}/hle-runtime-staged")
  file(MAKE_DIRECTORY "${_hle_fixture_stage}")

  function(recomp_add_hle_companion target output_name)
    add_library(${target} SHARED ${ARGN})
    target_include_directories(${target} PRIVATE
      "${PROJECT_SOURCE_DIR}/src" "${CMAKE_CURRENT_SOURCE_DIR}/fixture")
    target_compile_features(${target} PRIVATE cxx_std_20)
    target_link_libraries(${target} PRIVATE recomp_runtime)
    set_target_properties(${target} PROPERTIES
      OUTPUT_NAME "${output_name}"
      PREFIX "lib"
      RUNTIME_OUTPUT_DIRECTORY "${_hle_fixture_stage}"
      LIBRARY_OUTPUT_DIRECTORY "${_hle_fixture_stage}"
      ARCHIVE_OUTPUT_DIRECTORY "${_hle_fixture_stage}")
  endfunction()

  recomp_add_hle_companion(hle_fixture_stage recomp_dbghelp
    fixture/hle_stage_companion.cpp)
  recomp_add_hle_companion(hle_fixture_fail recomp_opengl
    fixture/hle_fail_companion.cpp)
  recomp_add_hle_companion(hle_fixture_data_fail recomp_xinput
    fixture/hle_data_fail_companion.cpp)
  recomp_add_hle_companion(hle_fixture_dep_child recomp_d3d9
    fixture/hle_dep_child.cpp)
  recomp_add_hle_companion(hle_fixture_dep_parent recomp_d3d8
    fixture/hle_dep_parent.cpp)
  target_link_libraries(hle_fixture_dep_parent PRIVATE hle_fixture_dep_child)

  add_executable(hle_runtime_fixture fixture/hle_runtime_fixture.cpp)
  target_include_directories(hle_runtime_fixture PRIVATE
    "${PROJECT_SOURCE_DIR}/src")
  target_compile_features(hle_runtime_fixture PRIVATE cxx_std_20)
  target_link_libraries(hle_runtime_fixture PRIVATE recomp_runtime recomp_d3d7
                        Threads::Threads)

  # The staged executable uses the companions in its own directory (the
  # runtime resolves companions beside the executable, not on PATH). Copy
  # it there after every dependency has been built.
  add_custom_target(hle_runtime_staged ALL
    COMMAND "${CMAKE_COMMAND}" -E copy_if_different
            "$<TARGET_FILE:hle_runtime_fixture>"
            "${_hle_fixture_stage}/hle_runtime_fixture.exe"
    COMMENT "Staging the HLE companion integration fixture")
  add_dependencies(hle_runtime_staged hle_runtime_fixture hle_fixture_stage
    hle_fixture_fail hle_fixture_data_fail hle_fixture_dep_parent
    hle_fixture_dep_child)

  set(_hle_fixture_staged_exe
      "${_hle_fixture_stage}/hle_runtime_fixture.exe")
  set(_hle_fixture_path
      "PATH=path_list_prepend:$<TARGET_FILE_DIR:recomp_runtime>")

  add_test(NAME hle_runtime_stage
    COMMAND "${_hle_fixture_staged_exe}" stage)
  add_test(NAME hle_runtime_fail_load
    COMMAND "${_hle_fixture_staged_exe}" fail-load)
  add_test(NAME hle_runtime_dependency
    COMMAND "${_hle_fixture_staged_exe}" dep)
  add_test(NAME hle_runtime_static_fallback
    COMMAND "${_hle_fixture_staged_exe}" static-fallback)
  add_test(NAME hle_runtime_modules
    COMMAND $<TARGET_FILE:hle_runtime_fixture> modules)
  add_test(NAME hle_runtime_data_failure
    COMMAND "${CMAKE_COMMAND}"
            "-DEXE=${_hle_fixture_staged_exe}"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/fixture/hle_data_failure_test.cmake")
  add_test(NAME hle_runtime_real_proc
    COMMAND $<TARGET_FILE:hle_runtime_fixture> real-proc)
  add_test(NAME hle_runtime_real_d3d
    COMMAND $<TARGET_FILE:hle_runtime_fixture> real-d3d)
  add_test(NAME hle_runtime_real_audio
    COMMAND $<TARGET_FILE:hle_runtime_fixture> real-audio)
  add_test(NAME hle_runtime_real_input
    COMMAND $<TARGET_FILE:hle_runtime_fixture> real-input)
  add_test(NAME hle_runtime_xinput32
    COMMAND $<TARGET_FILE:hle_runtime_fixture> xinput32)
  add_test(NAME hle_runtime_xinput64
    COMMAND $<TARGET_FILE:hle_runtime_fixture> xinput64)
  add_test(NAME hle_runtime_legacy
    COMMAND $<TARGET_FILE:hle_runtime_fixture> legacy)
  add_test(NAME hle_runtime_registry
    COMMAND $<TARGET_FILE:hle_runtime_fixture> registry)
  add_test(NAME hle_runtime_profile
    COMMAND $<TARGET_FILE:hle_runtime_fixture> profile)
  set_tests_properties(hle_runtime_xinput32 hle_runtime_xinput64 PROPERTIES
    ENVIRONMENT "HLE_XINPUT_FIXTURE_BACKGROUND=1;HLE_XINPUT_FIXTURE_TEST_PAD=1")
  set_tests_properties(hle_runtime_stage hle_runtime_fail_load
    hle_runtime_dependency hle_runtime_static_fallback hle_runtime_modules
    hle_runtime_data_failure hle_runtime_real_proc
    hle_runtime_real_d3d hle_runtime_real_audio hle_runtime_real_input
    hle_runtime_xinput32 hle_runtime_xinput64 hle_runtime_legacy
    hle_runtime_registry hle_runtime_profile
    PROPERTIES
    TIMEOUT 60
    ENVIRONMENT_MODIFICATION "${_hle_fixture_path}")
  # The two loader-barrier scenarios keep a companion in DllMain while
  # several threads resolve. Their event waits are bounded well below this,
  # but a loaded CI runner needs more than the default headroom.
  set_tests_properties(hle_runtime_stage hle_runtime_dependency
    PROPERTIES TIMEOUT 120)
endif()

# display_modes_test: the display mode list (hle/display_modes.h) for
# landscape and portrait desktops with a port's extra sizes, and the
# parser of <ID>_DISPLAY_EXTRA_MODES; portable.
add_executable(display_modes_test display_modes_test.cpp
               ${PROJECT_SOURCE_DIR}/src/runtime/hle/display_modes.cpp)
target_include_directories(display_modes_test PRIVATE ${PROJECT_SOURCE_DIR}/src)
target_compile_features(display_modes_test PRIVATE cxx_std_20)
add_test(NAME display_modes COMMAND display_modes_test)

# target_size_test: the size render targets and depth buffers are made at
# (gfx/target_size.h): RECOMP_RT_BOOST's sizes and cap, the scene's buffers
# at the internal resolution, and a port's scope of exact targets, on its
# thread only; portable.
add_executable(target_size_test target_size_test.cpp
               ${PROJECT_SOURCE_DIR}/src/runtime/gfx/target_size.cpp)
target_include_directories(target_size_test PRIVATE ${PROJECT_SOURCE_DIR}/src)
target_compile_features(target_size_test PRIVATE cxx_std_20)
target_link_libraries(target_size_test PRIVATE Threads::Threads)
add_test(NAME target_size COMMAND target_size_test)

# pad_effects_test: a pad's trigger effects (hle/pad_effects.h): the ranges
# they are brought into, the blocks and the effects state a DualSense takes,
# and the decision what a pad is sent next; portable.
add_executable(pad_effects_test pad_effects_test.cpp)
target_include_directories(pad_effects_test PRIVATE ${PROJECT_SOURCE_DIR}/src)
target_compile_features(pad_effects_test PRIVATE cxx_std_20)
add_test(NAME pad_effects COMMAND pad_effects_test)

# locale_test: the user's language (GameConfig::user_lang_id,
# <ID>_LANG_ID) as kernel32 answers it to a guest, one run per case: the
# default, a port's language, the switch over the port's, a malformed
# switch (decimal, without 0x) and a port's neutral language id (both
# fatal, their crash reports in the build tree); portable.
add_executable(locale_test locale_test.cpp)
target_link_libraries(locale_test PRIVATE recomp_runtime)
set(_locale_data XDG_DATA_HOME=${CMAKE_CURRENT_BINARY_DIR}/locale_data)
add_test(NAME locale_default COMMAND locale_test 0409 0409)
add_test(NAME locale_port COMMAND locale_test 0419 0419)
add_test(NAME locale_switch COMMAND locale_test 0407 0419)
add_test(NAME locale_switch_malformed COMMAND locale_test 0409 0409)
add_test(NAME locale_port_invalid COMMAND locale_test 0019 0019)
set_tests_properties(locale_default locale_port locale_port_invalid PROPERTIES
                     ENVIRONMENT ${_locale_data})
set_tests_properties(locale_switch PROPERTIES
                     ENVIRONMENT "${_locale_data};LOCALETEST_LANG_ID=0x0419")
set_tests_properties(locale_switch_malformed PROPERTIES
                     ENVIRONMENT "${_locale_data};LOCALETEST_LANG_ID=1049"
                     PASS_REGULAR_EXPRESSION "FATAL: LANG_ID=1049: expected 0x and a language id")
set_tests_properties(locale_port_invalid PROPERTIES
                     PASS_REGULAR_EXPRESSION "FATAL: GameConfig::user_lang_id 0019: not a language id")

# file_paths_test: drive-relative names must reach the installed file,
# including the Windows-style benchmark recording path.
add_executable(file_paths_test file_paths_test.cpp)
target_link_libraries(file_paths_test PRIVATE recomp_runtime)
add_test(NAME file_paths COMMAND file_paths_test)
# buffer_contents_test: versions of Direct3D buffer contents
# (runtime/hle/buffer_contents.h: locks, unlocks, rewritten buffers);
# portable.
add_executable(buffer_contents_test buffer_contents_test.cpp)
target_include_directories(buffer_contents_test PRIVATE ${PROJECT_SOURCE_DIR}/src)
target_compile_features(buffer_contents_test PRIVATE cxx_std_20)
target_link_libraries(buffer_contents_test PRIVATE Threads::Threads)
add_test(NAME buffer_contents COMMAND buffer_contents_test)

# guest_memory_test: the guest arena's reserve, commit, protect and
# decommit contract on the host backend; portable.
add_executable(guest_memory_test guest_memory_test.cpp)
target_link_libraries(guest_memory_test PRIVATE recomp_image)
add_test(NAME guest_memory COMMAND guest_memory_test)

# runtime_fixture: self-contained 32-bit PEs (built with an i686 MinGW
# cross compiler) lifted at build time and run through the Windows x64
# host runtime. Each reaches the entry point, calls HLE imports, and exits
# with 42. `exit` checks the 16-bit PUSHF/POPF forms and the
# KUSER_SHARED_DATA page, then calls ExitThread; `mapping` exercises file
# I/O, an in-arena file-mapping view, and a launcher-seeded named mapping;
# `filetext` checks binary CRLF
# reads and seeks, INI reads and the global profile flush; `sections`
# places its entry in a second executable section and jumps indirectly
# into .text.
#
# ONLY lists the addresses to lift (default: the usual .text entry at
# 0x401000); LDFLAGS are extra linker options for fixtures with a custom
# section layout.
function(recomp_add_runtime_fixture test_name guest_name source)
  cmake_parse_arguments(FIX "FAST_FAULT_CONTEXT;EXPECT_FAULT;X64" "MANIFEST;LAUNCHER;FUNCTIONS3;FATAL_VA"
    "ONLY;LDFLAGS;IMPORT_LIBS" ${ARGN})
  set(_fix "${CMAKE_CURRENT_BINARY_DIR}/fixture-${guest_name}")
  file(MAKE_DIRECTORY "${_fix}/symbols" "${_fix}/generated")
  # FUNCTIONS3 exercises the plain va/end_va/name function list (no Ghidra
  # columns); the entry's name comes from the third column.
  if(FIX_FUNCTIONS3)
    file(WRITE "${_fix}/symbols/functions.tsv"
      "va\tend_va\tname\n00401000\t00401080\tentry\n")
  else()
    file(WRITE "${_fix}/symbols/functions.tsv" "header\n")
  endif()
  file(WRITE "${_fix}/symbols/exports.tsv" "header\n")
  file(WRITE "${_fix}/symbols/jumptables.tsv" "header\n")
  if(FIX_MANIFEST)
    set(_manifest "${CMAKE_CURRENT_SOURCE_DIR}/fixture/${FIX_MANIFEST}")
    # A symbol outside the scope must not be turned into a lifted entry.
    file(APPEND "${_fix}/symbols/functions.tsv" "00406010\t00406010\t00406015\t1\tfalse\t0\t\texcluded\n")
  else()
    if(NOT FIX_ONLY)
      if(FIX_X64)
        set(FIX_ONLY entry)
      else()
        set(FIX_ONLY 00401000)
      endif()
    endif()
    string(REPLACE ";" "," FIX_ONLY "${FIX_ONLY}")
    set(_only --only "${FIX_ONLY}")
    set(_manifest "${_fix}/empty.manifest")
    file(WRITE "${_manifest}" "")
  endif()
  if(NOT FIX_LAUNCHER)
    set(FIX_LAUNCHER launcher.cpp)
  endif()
  if(FIX_FAST_FAULT_CONTEXT)
    set(_fault_context --fault-context fast)
  endif()
  if(FIX_X64)
    set(_guest_cc "${CMAKE_C_COMPILER}")
    set(_guest_bits 64)
    set(_entry entry)
    get_filename_component(_guest_cc_bin "${_guest_cc}" DIRECTORY)
  else()
    set(_guest_cc "${RECOMP_I686_CC}")
    set(_guest_bits 32)
    set(_entry _entry)
    set(_guest_cc_bin "${RECOMP_I686_BIN}")
  endif()

  add_custom_command(
    OUTPUT "${_fix}/${guest_name}.exe"
    COMMAND "${CMAKE_COMMAND}" -E env "PATH=${_guest_cc_bin};$ENV{PATH}"
            "${_guest_cc}" -m${_guest_bits} -nostdlib -O2
            "-Wl,--entry,${_entry}" "-Wl,--subsystem,console"
            ${FIX_LDFLAGS}
            -o "${_fix}/${guest_name}.exe"
            "${CMAKE_CURRENT_SOURCE_DIR}/fixture/${source}" -lkernel32 ${FIX_IMPORT_LIBS}
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/fixture/${source}"
    COMMENT "Building the ${_guest_bits}-bit runtime fixture ${guest_name}"
    VERBATIM)

  add_custom_command(
    OUTPUT "${_fix}/generated/gen_000.cpp" "${_fix}/generated/table.cpp"
    COMMAND "${CMAKE_COMMAND}" -E env "PATH=$<TARGET_FILE_DIR:recomp_image>;$ENV{PATH}"
            "$<TARGET_FILE:recomp_lift>" --exe "${_fix}/${guest_name}.exe"
            --symbols "${_fix}/symbols" --manifest "${_manifest}"
            ${_only} ${_fault_context} --out "${_fix}/generated"
    DEPENDS recomp_lift "${_fix}/${guest_name}.exe" "${_manifest}"
    COMMENT "Lifting the ${_guest_bits}-bit runtime fixture ${guest_name}"
    VERBATIM)

  add_executable(${test_name}_launcher
    fixture/${FIX_LAUNCHER}
    "${_fix}/generated/gen_000.cpp"
    "${_fix}/generated/table.cpp"
    "${PROJECT_SOURCE_DIR}/src/runtime/lifted_table.cpp")
  target_include_directories(${test_name}_launcher PRIVATE "${PROJECT_SOURCE_DIR}/src")
  target_compile_features(${test_name}_launcher PRIVATE cxx_std_20)
  target_compile_options(${test_name}_launcher PRIVATE -O2
    -fno-strict-aliasing ${RECOMP_X87_FP_FLAGS})
  target_link_libraries(${test_name}_launcher PRIVATE recomp_runtime)
  if(FIX_EXPECT_FAULT OR FIX_FATAL_VA)
    add_test(NAME ${test_name} COMMAND "${CMAKE_COMMAND}"
      "-DLAUNCHER=$<TARGET_FILE:${test_name}_launcher>"
      "-DIMAGE=${_fix}/${guest_name}.exe"
      "-DGENERATED=${_fix}/generated/gen_000.cpp"
      "-DFATAL_VA=${FIX_FATAL_VA}"
      -P "${CMAKE_CURRENT_SOURCE_DIR}/fixture/fault_context_fatal.cmake")
  else()
    add_test(NAME ${test_name} COMMAND ${test_name}_launcher "${_fix}/${guest_name}.exe")
  endif()
  set_tests_properties(${test_name} PROPERTIES
    ENVIRONMENT_MODIFICATION
    "PATH=path_list_prepend:$<TARGET_FILE_DIR:recomp_runtime>")
endfunction()

if(WIN32)
  if(MINGW AND CMAKE_SIZEOF_VOID_P EQUAL 8)
    recomp_add_runtime_fixture(runtime_fault_context_x64_fixture fault_context_x64
      fault_context_x64.c X64 FATAL_VA 180000000)
    set_tests_properties(runtime_fault_context_x64_fixture PROPERTIES TIMEOUT 15)
  endif()
  get_filename_component(_recomp_compiler_bin "${CMAKE_C_COMPILER}" DIRECTORY)
  get_filename_component(_recomp_msys_prefix "${_recomp_compiler_bin}" DIRECTORY)
  get_filename_component(_recomp_msys_root "${_recomp_msys_prefix}" DIRECTORY)
  find_program(RECOMP_I686_CC NAMES i686-w64-mingw32-gcc
    HINTS "${_recomp_msys_root}/mingw32/bin" "$ENV{MSYSTEM_PREFIX}/../mingw32/bin")
  if(RECOMP_I686_CC)
    get_filename_component(RECOMP_I686_BIN "${RECOMP_I686_CC}" DIRECTORY)
    include(fixture/fault_modules.cmake)
    recomp_add_runtime_fixture(runtime_fixture exit guest.c)
    recomp_add_runtime_fixture(runtime_mapping_fixture mapping mapping.c)
    recomp_add_runtime_fixture(runtime_thread_fixture thread thread.c)
    recomp_add_runtime_fixture(runtime_filetext_fixture filetext filetext.c)
    recomp_add_runtime_fixture(runtime_wide_window_fixture wide_window wide_window.c
      ONLY 00401000 00406000 00406800 IMPORT_LIBS -luser32
      LDFLAGS "-Wl,--section-start,.wndproc=0x406000"
              "-Wl,--section-start,.enumproc=0x406800"
              "-Wl,--section-start,.reloc=0x408000")
    set_tests_properties(runtime_wide_window_fixture PROPERTIES TIMEOUT 15)
    recomp_add_runtime_fixture(runtime_sections_fixture sections sections.s
      ONLY 00401000 00402000
      LDFLAGS "-Wl,--section-start,.rkstub=0x401000"
              "-Wl,--section-start,.text=0x402000")
    recomp_add_runtime_fixture(runtime_single_step_fixture single_step single_step.s
      ONLY 00401000 00401080)
    set_tests_properties(runtime_single_step_fixture PROPERTIES TIMEOUT 15)
    # A byte-indexed two-level switch with a repeated target, recovered
    # from the image (no jumptables.tsv entry), from a plain three-column
    # function list.
    recomp_add_runtime_fixture(runtime_switch2_fixture switch2 switch2.s FUNCTIONS3)
    set_tests_properties(runtime_switch2_fixture PROPERTIES TIMEOUT 15)
    recomp_add_runtime_fixture(runtime_switch_neg_fixture switch_neg switch_neg.s)
    set_tests_properties(runtime_switch_neg_fixture PROPERTIES TIMEOUT 15)
    recomp_add_runtime_fixture(runtime_weak_data_fixture weak_data weak_data.s
      MANIFEST weak_data.manifest)
    set_tests_properties(runtime_weak_data_fixture PROPERTIES TIMEOUT 15)
    file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fixture-weak_data/filter-out")
    add_test(NAME runtime_weak_data_filter
      COMMAND "${CMAKE_COMMAND}" -E env "PATH=$<TARGET_FILE_DIR:recomp_image>;$ENV{PATH}"
        "$<TARGET_FILE:recomp_lift>"
        --exe "${CMAKE_CURRENT_BINARY_DIR}/fixture-weak_data/weak_data.exe"
        --symbols "${CMAKE_CURRENT_BINARY_DIR}/fixture-weak_data/symbols"
        --manifest "${CMAKE_CURRENT_SOURCE_DIR}/fixture/weak_data.manifest"
        --out "${CMAKE_CURRENT_BINARY_DIR}/fixture-weak_data/filter-out")
    set_tests_properties(runtime_weak_data_filter PROPERTIES
      PASS_REGULAR_EXPRESSION "skipped 1 weak data target\\(s\\)")
    recomp_add_runtime_fixture(runtime_legacy_insn_fixture legacy_insn legacy_insn.s)
    set_tests_properties(runtime_legacy_insn_fixture PROPERTIES TIMEOUT 15)
    recomp_add_runtime_fixture(runtime_fault_context_fixture fault_context fault_context.c
      MANIFEST fault_context.manifest)
    recomp_add_runtime_fixture(runtime_fault_context_fast_fixture fault_context_fast fault_context.c
      MANIFEST fault_context.manifest FAST_FAULT_CONTEXT EXPECT_FAULT)
    add_test(NAME lift_fault_context_classification COMMAND "${CMAKE_COMMAND}"
      "-DGENERATED=${CMAKE_CURRENT_BINARY_DIR}/fixture-fault_context/generated/gen_000.cpp"
      -P "${CMAKE_CURRENT_SOURCE_DIR}/fixture/fault_context_classification.cmake")
    set_tests_properties(runtime_fault_context_fixture runtime_fault_context_fast_fixture
      PROPERTIES TIMEOUT 15)
    recomp_add_runtime_fixture(runtime_scoped_fixture scoped scoped.s
      MANIFEST scoped.manifest LAUNCHER scoped_launcher.cpp
      LDFLAGS "-Wl,--section-start,.extcode=0x406000")
    recomp_add_runtime_fixture(runtime_scoped_fast_fixture scoped_fast scoped.s
      MANIFEST scoped.manifest LAUNCHER scoped_launcher.cpp FAST_FAULT_CONTEXT
      LDFLAGS "-Wl,--section-start,.extcode=0x406000")
    foreach(mode IN ITEMS scoped scoped_fast)
      add_test(NAME runtime_${mode}_excluded
        COMMAND "${CMAKE_COMMAND}"
          "-DLAUNCHER=$<TARGET_FILE:runtime_${mode}_fixture_launcher>"
          "-DIMAGE=${CMAKE_CURRENT_BINARY_DIR}/fixture-${mode}/${mode}.exe"
          -P "${CMAKE_CURRENT_SOURCE_DIR}/fixture/scoped_excluded.cmake")
      set_tests_properties(runtime_${mode}_excluded PROPERTIES
        ENVIRONMENT_MODIFICATION
        "PATH=path_list_prepend:$<TARGET_FILE_DIR:recomp_runtime>")
    endforeach()
    add_test(NAME lift_scoped_return_jump_validation
      COMMAND "${CMAKE_COMMAND}"
        "-DLIFTER=$<TARGET_FILE:recomp_lift>"
        "-DIMAGE=${CMAKE_CURRENT_BINARY_DIR}/fixture-scoped/scoped.exe"
        "-DSYMBOLS=${CMAKE_CURRENT_BINARY_DIR}/fixture-scoped/symbols"
        "-DMANIFEST=${CMAKE_CURRENT_SOURCE_DIR}/fixture/scoped.manifest"
        "-DWORK=${CMAKE_CURRENT_BINARY_DIR}/fixture-scoped/validation"
        "-DPRECISE=${CMAKE_CURRENT_BINARY_DIR}/fixture-scoped/generated/gen_000.cpp"
        "-DFAST=${CMAKE_CURRENT_BINARY_DIR}/fixture-scoped_fast/generated/gen_000.cpp"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/fixture/scoped_return_jump_validation.cmake")
    set_tests_properties(lift_scoped_return_jump_validation PROPERTIES
      ENVIRONMENT_MODIFICATION
      "PATH=path_list_prepend:$<TARGET_FILE_DIR:recomp_image>")
    # 00401000 is FillCallback: D3DXFillTexture calls it indirectly, so the
    # entry's callees do not discover it.
    recomp_add_runtime_fixture(runtime_d3d9_frame_fixture d3d9_frame d3d9_frame.c
      ONLY entry 00401000 IMPORT_LIBS "-luser32;-ld3d9;-ld3dx9_35"
      LAUNCHER d3d9_frame_launcher.cpp)
    set_tests_properties(runtime_d3d9_frame_fixture PROPERTIES TIMEOUT 30)
    if(TARGET recomp_compat)
      add_test(NAME compat_imports
        COMMAND "${CMAKE_COMMAND}"
          "-DCOMPAT=$<TARGET_FILE:recomp_compat>"
          "-DIMAGE=${CMAKE_CURRENT_BINARY_DIR}/fixture-d3d9_frame/d3d9_frame.exe"
          "-DMANIFEST=${CMAKE_BINARY_DIR}/hle-manifest.tsv"
          -P "${CMAKE_CURRENT_SOURCE_DIR}/fixture/compat_imports.cmake")
    endif()
  else()
    message(STATUS "runtime_fixture: i686-w64-mingw32-gcc not found; tests skipped")
  endif()
endif()


# surfaces) through real page faults. Its fixture installs POSIX signal
# handlers, so it is POSIX-only; Windows lazy pages are exercised by the
# runtime fixture instead.
if(NOT WIN32)
  add_executable(lazy_mem_test lazy_mem_test.cpp
                 ${PROJECT_SOURCE_DIR}/src/runtime/lazy_mem.cpp
                 ${PROJECT_SOURCE_DIR}/src/runtime/guest_memory.cpp
                 ${PROJECT_SOURCE_DIR}/src/runtime/guest_alloc.cpp)
  target_include_directories(lazy_mem_test PRIVATE ${PROJECT_SOURCE_DIR}/src)
  target_compile_features(lazy_mem_test PRIVATE cxx_std_20)
  target_link_libraries(lazy_mem_test PRIVATE Threads::Threads)
  add_test(NAME lazy_mem COMMAND lazy_mem_test)
endif()

# wmvcore_test: the Windows Media synchronous reader (hle/wmvcore.cpp)
# called through its import thunk and COM vtables in a guest arena, on the
# MP3 files in wmvcore/ (decoded PCM against the signals they were encoded
# from); portable.
if(TARGET recomp_wmvcore)
  add_executable(wmvcore_test wmvcore_test.cpp)
  target_link_libraries(wmvcore_test PRIVATE recomp_runtime recomp_wmvcore Threads::Threads)
  add_test(NAME wmvcore COMMAND wmvcore_test ${CMAKE_CURRENT_SOURCE_DIR}/wmvcore)
endif()

# bink_source_test: where BinkOpen's movie comes from (hle/bink_source.h): a
# file name, the file in memory, and a file handle of the guest's, whose
# movie is mapped from its position on while the handle is left open where
# it was; BinkOpen itself, through its import thunk, on a handle at a movie,
# at a 512 MB one (a sparse file: no room taken) and on handles that give no
# movie. Its files go into the build tree; portable.
if(TARGET recomp_bink)
  add_executable(bink_source_test bink_source_test.cpp)
  target_link_libraries(bink_source_test PRIVATE recomp_runtime recomp_bink Threads::Threads)
  if(WIN32)
    target_link_libraries(bink_source_test PRIVATE psapi)
  endif()
  add_test(NAME bink_source COMMAND bink_source_test ${CMAKE_CURRENT_BINARY_DIR})
endif()

# bink_play_test: where a Bink movie is and when its frames are due
# (hle/bink_play.h): key frames by BinkGetKeyFrame's flags, what BinkGoto
# decodes and queues, the pacing of BinkWait; then the calls themselves,
# through their import thunks, on movies it writes (key frames of one colour
# each, the frames between them copies, a block of sound a frame at a level
# of its own; some with a frame that is refused or not whole), with its own
# clock and the mixer played by the test. Its files go into the build tree;
# portable.
if(TARGET recomp_bink)
  add_executable(bink_play_test bink_play_test.cpp)
  target_link_libraries(bink_play_test PRIVATE recomp_runtime recomp_bink Threads::Threads)
  add_test(NAME bink_play COMMAND bink_play_test ${CMAKE_CURRENT_BINARY_DIR})
endif()

# shared_heap_test: the heap a graphics device reads in place (retired
# blocks freed as its frames finish, runtime/hle/shared_heap.h) and the
# address-space and heap statistics behind <ID>_MEM_REPORT; portable.
add_executable(shared_heap_test shared_heap_test.cpp
               ${PROJECT_SOURCE_DIR}/src/runtime/hle/shared_heap.cpp
               ${PROJECT_SOURCE_DIR}/src/runtime/guest_memory.cpp
               ${PROJECT_SOURCE_DIR}/src/runtime/guest_alloc.cpp)
target_include_directories(shared_heap_test PRIVATE ${PROJECT_SOURCE_DIR}/src)
target_compile_features(shared_heap_test PRIVATE cxx_std_20)
target_link_libraries(shared_heap_test PRIVATE Threads::Threads)
add_test(NAME shared_heap COMMAND shared_heap_test)

# lift_semantics_test checks the integer/flag helpers in lifted.h against
# the host CPU the same way.
if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64)$")
  add_executable(lift_semantics_test lift_semantics_test.cpp)
  target_include_directories(lift_semantics_test PRIVATE ${PROJECT_SOURCE_DIR}/src)
  target_compile_features(lift_semantics_test PRIVATE cxx_std_20)
  target_compile_options(lift_semantics_test PRIVATE -O1)
  add_test(NAME lift_semantics COMMAND lift_semantics_test)
  set_tests_properties(lift_semantics PROPERTIES TIMEOUT 300)
endif()

# HLSL translator: each shader in hlsl/ through recomp_hlslc, then
# glslangValidator (the GLSL must compile for Vulkan), with the reflection
# (constant table, inputs, varyings, samplers) compared with its
# <name>.reflect; error.hlsl must fail.
function(recomp_hlsl_test name src stage)  # ARGN: recomp_hlslc arguments
  string(REPLACE ";" "|" _args "${ARGN}")
  add_test(NAME hlsl_${name} COMMAND "${CMAKE_COMMAND}"
           -DHLSLC=$<TARGET_FILE:recomp_hlslc> -DGLSLANG=${RECOMP_GLSLANG}
           -DSRC=${CMAKE_CURRENT_SOURCE_DIR}/hlsl/${src}.hlsl -DSTAGE=${stage}
           -DARGS=${_args} -DPRELUDE=${CMAKE_CURRENT_SOURCE_DIR}/hlsl/prelude.glsl
           -DOUT=${CMAKE_CURRENT_BINARY_DIR}/hlsl_${name}.${stage}
           -DEXPECT=${CMAKE_CURRENT_SOURCE_DIR}/hlsl/${name}.reflect
           -P ${CMAKE_CURRENT_SOURCE_DIR}/hlsl/run.cmake)
endfunction()
recomp_hlsl_test(vs_features vs_features vert -T vs_3_0 -E main)
recomp_hlsl_test(ps_features ps_features frag -T ps_3_0 -E main)
recomp_hlsl_test(preprocess preprocess frag -T ps_2_0 -E main -D FROM_COMMAND_LINE=0.5)
recomp_hlsl_test(sm2_vs sm2 vert -T vs_2_0 -E vs)
recomp_hlsl_test(sm2_ps sm2 frag -T ps_2_0 -E ps)
add_test(NAME hlsl_error COMMAND recomp_hlslc ${CMAKE_CURRENT_SOURCE_DIR}/hlsl/error.hlsl
         -T ps_3_0 -E main)
set_tests_properties(hlsl_error PROPERTIES WILL_FAIL TRUE)

# The bytecode translator on hand-assembled shaders (shader models
# 1.1-3.0); each translation must compile with glslangValidator.
add_executable(hlsl_frontend_test hlsl_frontend_test.cpp)
target_link_libraries(hlsl_frontend_test PRIVATE recomp_hlsl)
add_test(NAME hlsl_frontend COMMAND hlsl_frontend_test)

add_executable(hlsl_bytecode_test hlsl_bytecode_test.cpp)
target_link_libraries(hlsl_bytecode_test PRIVATE recomp_hlsl)
add_test(NAME hlsl_bytecode COMMAND hlsl_bytecode_test ${RECOMP_GLSLANG}
         ${CMAKE_CURRENT_SOURCE_DIR}/hlsl/prelude.glsl ${CMAKE_CURRENT_BINARY_DIR})
# Translated vertex shaders that also write their positions to memory
# (captured draws of the ray-traced scene).
add_executable(hlsl_capture_position_test hlsl_capture_position_test.cpp)
target_link_libraries(hlsl_capture_position_test PRIVATE recomp_hlsl)
add_test(NAME hlsl_capture_position COMMAND hlsl_capture_position_test ${RECOMP_GLSLANG}
         ${CMAKE_CURRENT_SOURCE_DIR}/hlsl/prelude.glsl ${CMAKE_CURRENT_BINARY_DIR})
# What compiled shaders say about a pixel's coverage (alpha-tested
# geometry in the ray-traced scene).
add_executable(hlsl_alpha_source_test hlsl_alpha_source_test.cpp)
target_link_libraries(hlsl_alpha_source_test PRIVATE recomp_hlsl)
add_test(NAME hlsl_alpha_source COMMAND hlsl_alpha_source_test)

# metal_depth_test: reversed depth on the Metal backend (gfx/reversed_z.h):
# translated shaders with the Metal prelude, drawn on the GPU as D3D9
# stores depth and reversed, must store mirrored values and pass the same
# depth tests; decals cover the walls they lie on, jittered with them
# (skipped without a Metal device); macOS.
if(APPLE)
  add_executable(metal_depth_test metal_depth_test.mm)
  set_source_files_properties(metal_depth_test.mm PROPERTIES COMPILE_OPTIONS "-fobjc-arc;-std=c++20")
  target_link_libraries(metal_depth_test PRIVATE recomp_gfx recomp_hlsl "-framework Metal"
                        "-framework Foundation")
  add_test(NAME metal_depth COMMAND metal_depth_test)
  set_tests_properties(metal_depth PROPERTIES SKIP_RETURN_CODE 77)
endif()

# rt_scene_test: the ray-traced scene (gfx/rt_scene.h): meshes gathered on
# the CPU, then BLASes, TLAS, winding, the cache and the debug view traced
# on the GPU (skipped without hardware ray tracing); macOS.
if(APPLE)
  add_executable(rt_scene_test rt_scene_test.mm)
  set_source_files_properties(rt_scene_test.mm PROPERTIES COMPILE_OPTIONS "-fobjc-arc;-std=c++20")
  target_link_libraries(rt_scene_test PRIVATE recomp_gfx "-framework Metal" "-framework Foundation")
  add_test(NAME rt_scene COMMAND rt_scene_test)
  set_tests_properties(rt_scene PROPERTIES SKIP_RETURN_CODE 77)
endif()

# rt_capture_test: captured draws of the ray-traced scene: translated
# vertex shaders' capture variants run in a render pass after their draws
# (with Metal's API validation), their positions to world space, BLASes
# and rays (skipped without hardware ray tracing); macOS.
if(APPLE)
  add_executable(rt_capture_test rt_capture_test.mm)
  set_source_files_properties(rt_capture_test.mm PROPERTIES COMPILE_OPTIONS "-fobjc-arc;-std=c++20")
  target_link_libraries(rt_capture_test PRIVATE recomp_gfx recomp_hlsl "-framework Metal" "-framework Foundation")
  add_test(NAME rt_capture COMMAND rt_capture_test)
  set_tests_properties(rt_capture PROPERTIES SKIP_RETURN_CODE 77 ENVIRONMENT "MTL_DEBUG_LAYER=1")
endif()

# rt_shadow_test: ray-traced shadow masks (gfx/rt_shadow.h) from a depth
# buffer and a light direction, traced against a scene (gfx/rt_scene.h),
# with Metal's API validation (a depth drawn through the Metal prelude
# among them); the backend's choices; which draws go into the scene from
# which passes, deduped (skipped without hardware ray tracing); macOS.
if(APPLE)
  add_executable(rt_shadow_test rt_shadow_test.mm)
  set_source_files_properties(rt_shadow_test.mm PROPERTIES COMPILE_OPTIONS "-fobjc-arc;-std=c++20")
  target_link_libraries(rt_shadow_test PRIVATE recomp_gfx recomp_hlsl "-framework Metal" "-framework Foundation")
  add_test(NAME rt_shadow COMMAND rt_shadow_test)
  set_tests_properties(rt_shadow PROPERTIES SKIP_RETURN_CODE 77 ENVIRONMENT "MTL_DEBUG_LAYER=1")
endif()

# rt_light_shadow_test: ray-traced shadow masks of local lights (gfx/
# rt_shadow.h: a point or spot light's position, radius, cone and lamp gap,
# the mask over the light's bounds on screen) against a scene, with Metal's
# API validation; the backend's choices over a frame's lights on the CPU
# (the GPU part skipped without hardware ray tracing); macOS.
if(APPLE)
  add_executable(rt_light_shadow_test rt_light_shadow_test.mm)
  set_source_files_properties(rt_light_shadow_test.mm PROPERTIES COMPILE_OPTIONS "-fobjc-arc;-std=c++20")
  target_link_libraries(rt_light_shadow_test PRIVATE recomp_gfx "-framework Metal" "-framework Foundation")
  add_test(NAME rt_light_shadow COMMAND rt_light_shadow_test)
  set_tests_properties(rt_light_shadow PROPERTIES SKIP_RETURN_CODE 77 ENVIRONMENT "MTL_DEBUG_LAYER=1")
endif()

# rt_accumulate_test: the accumulation of a sparsely traced term over
# frames (gfx/rt_accumulate.h) against synthetic scenes whose term is known
# at every pixel (still, an occluder moved, the camera moving, disocclusion,
# resets, uniform regions), with Metal's API validation; the sun's mask
# traced and accumulated against one traced at every pixel, and as before
# without it, on GPUs with hardware ray tracing; macOS.
if(APPLE)
  add_executable(rt_accumulate_test rt_accumulate_test.mm)
  set_source_files_properties(rt_accumulate_test.mm PROPERTIES COMPILE_OPTIONS "-fobjc-arc;-std=c++20")
  target_link_libraries(rt_accumulate_test PRIVATE recomp_gfx "-framework Metal" "-framework Foundation")
  add_test(NAME rt_accumulate COMMAND rt_accumulate_test)
  set_tests_properties(rt_accumulate PROPERTIES SKIP_RETURN_CODE 77 ENVIRONMENT "MTL_DEBUG_LAYER=1")
endif()

# rt_many_lights_test: a frame's many local lights lit with ray-traced
# shadows over a G-buffer (gfx/rt_many_lights.h): the bins on the CPU; on
# GPUs with hardware ray tracing the light against the model's formula, no
# light through a wall, pixel classes, no lag behind a moving occluder, many
# lights' mean over frames, the passes' time at 3440 x 1440; macOS.
if(APPLE)
  add_executable(rt_many_lights_test rt_many_lights_test.mm)
  set_source_files_properties(rt_many_lights_test.mm PROPERTIES COMPILE_OPTIONS "-fobjc-arc;-std=c++20")
  target_link_libraries(rt_many_lights_test PRIVATE recomp_gfx "-framework Metal" "-framework Foundation")
  add_test(NAME rt_many_lights COMMAND rt_many_lights_test)
  set_tests_properties(rt_many_lights PROPERTIES SKIP_RETURN_CODE 77)
endif()

# rt_reflection_test: ray-traced reflections (gfx/rt_reflection.h) over a
# synthetic G-buffer, shaded with the scene's hit data and materials
# (gfx/rt_scene.h: RtHitPrim, RtMaterial version 2), with Metal's API
# validation; the albedo's source (gfx/rt_alpha.h) on the CPU (skipped
# without hardware ray tracing); macOS.
if(APPLE)
  add_executable(rt_reflection_test rt_reflection_test.mm)
  set_source_files_properties(rt_reflection_test.mm PROPERTIES COMPILE_OPTIONS "-fobjc-arc;-std=c++20")
  target_link_libraries(rt_reflection_test PRIVATE recomp_gfx recomp_hlsl "-framework Metal" "-framework Foundation")
  add_test(NAME rt_reflection COMMAND rt_reflection_test)
  set_tests_properties(rt_reflection PROPERTIES SKIP_RETURN_CODE 77 ENVIRONMENT "MTL_DEBUG_LAYER=1")
endif()

# rt_forward_reflection_test: ray-traced reflections traced by forward
# pixel shaders themselves (gfx/rt_forward_reflection.h): the MSL patch, a
# draw's parameters and why it traces nothing on the CPU; a translated
# shader patched, drawn against a scene, with Metal's API validation
# (skipped without ray tracing from render pipelines); macOS.
if(APPLE)
  add_executable(rt_forward_reflection_test rt_forward_reflection_test.mm)
  set_source_files_properties(rt_forward_reflection_test.mm PROPERTIES COMPILE_OPTIONS "-fobjc-arc;-std=c++20")
  target_link_libraries(rt_forward_reflection_test PRIVATE recomp_gfx recomp_hlsl "-framework Metal"
                        "-framework Foundation")
  add_test(NAME rt_forward_reflection COMMAND rt_forward_reflection_test)
  set_tests_properties(rt_forward_reflection PROPERTIES SKIP_RETURN_CODE 77 ENVIRONMENT "MTL_DEBUG_LAYER=1")
endif()

# rt_forward_cost_test: what a forward pixel shader's ray queries cost to
# compile (a pipeline made in a frame stalls it): a shader with a game's
# most calls patched, its library and pipeline timed; macOS.
if(APPLE)
  add_executable(rt_forward_cost_test rt_forward_cost_test.mm)
  set_source_files_properties(rt_forward_cost_test.mm PROPERTIES COMPILE_OPTIONS "-fobjc-arc;-std=c++20")
  target_link_libraries(rt_forward_cost_test PRIVATE recomp_gfx "-framework Metal" "-framework Foundation")
  add_test(NAME rt_forward_cost COMMAND rt_forward_cost_test)
  set_tests_properties(rt_forward_cost PROPERTIES SKIP_RETURN_CODE 77)
endif()

# rt_denoise_test: MetalFX's denoiser of the lit scene (gfx/rt_denoise.h):
# the camera's split on the CPU; on a GPU and system that have the denoiser
# (macOS 26, Apple9; else exit 77) the scaler made at 1:1, noise averaged
# away with the mean kept, a panning pattern followed by its motion without
# a ghost, a reset dropping the history, the guides and the reactive mask
# against CPU references, and the soft shadows' cone directions
# (gfx/rt_shadow.h); with Metal's API validation; macOS.
if(APPLE)
  add_executable(rt_denoise_test rt_denoise_test.mm)
  set_source_files_properties(rt_denoise_test.mm PROPERTIES COMPILE_OPTIONS "-fobjc-arc;-std=c++20")
  target_link_libraries(rt_denoise_test PRIVATE recomp_gfx "-framework Metal" "-framework Foundation")
  add_test(NAME rt_denoise COMMAND rt_denoise_test)
  set_tests_properties(rt_denoise PROPERTIES SKIP_RETURN_CODE 77 ENVIRONMENT "MTL_DEBUG_LAYER=1")
endif()

# metal_output_curve_test: the curve the Metal backend puts the frame
# through on its way to the window (gfx/output_curve.h), its setting and
# output_curve on the GPU against the curves written out (the GPU part
# skipped without a Metal device); macOS.
if(APPLE)
  add_executable(metal_output_curve_test metal_output_curve_test.mm)
  set_source_files_properties(metal_output_curve_test.mm PROPERTIES COMPILE_OPTIONS "-fobjc-arc;-std=c++20")
  target_include_directories(metal_output_curve_test PRIVATE "${PROJECT_SOURCE_DIR}/src")
  target_link_libraries(metal_output_curve_test PRIVATE "-framework Metal" "-framework Foundation")
  add_test(NAME metal_output_curve COMMAND metal_output_curve_test)
  set_tests_properties(metal_output_curve PROPERTIES SKIP_RETURN_CODE 77)
endif()

# metal_archive_test: pipelines kept compiled between runs on the Metal
# backend (gfx/metal_archive.h): found in a later archive, a damaged shard,
# another scope, the shard cap (skipped without a Metal device); macOS.
if(APPLE)
  add_executable(metal_archive_test metal_archive_test.mm
                 "${PROJECT_SOURCE_DIR}/src/runtime/gfx/metal_archive.mm")
  set_source_files_properties(metal_archive_test.mm "${PROJECT_SOURCE_DIR}/src/runtime/gfx/metal_archive.mm"
    PROPERTIES COMPILE_OPTIONS "-fobjc-arc;-std=c++20")
  target_include_directories(metal_archive_test PRIVATE "${PROJECT_SOURCE_DIR}/src")
  target_link_libraries(metal_archive_test PRIVATE "-framework Metal" "-framework Foundation")
  add_test(NAME metal_archive COMMAND metal_archive_test)
  set_tests_properties(metal_archive PROPERTIES SKIP_RETURN_CODE 77)
endif()

# metal_new_target_test: a new render target on the Metal backend
# (gfx/metal_new_target.h) holds zeros in every level, whatever the
# texture held before (skipped without a Metal device); macOS.
if(APPLE)
  add_executable(metal_new_target_test metal_new_target_test.mm)
  set_source_files_properties(metal_new_target_test.mm PROPERTIES COMPILE_OPTIONS "-fobjc-arc;-std=c++20")
  target_include_directories(metal_new_target_test PRIVATE "${PROJECT_SOURCE_DIR}/src")
  target_link_libraries(metal_new_target_test PRIVATE "-framework Metal" "-framework Foundation")
  add_test(NAME metal_new_target COMMAND metal_new_target_test)
  set_tests_properties(metal_new_target PROPERTIES SKIP_RETURN_CODE 77)
endif()

# metal_target_device_test: the same through the Metal device itself
# (CreateTexture, with a hidden window): a new render target never drawn
# reads back zeros, and what is filled or uploaded into one in the frame it
# was made in, or a frame later, is what reads back (skipped without a
# Metal device or a window). The device's caches go to a home folder in
# the build tree; macOS.
if(APPLE AND NOT RECOMP_IOS)
  add_executable(metal_target_device_test metal_target_device_test.cpp)
  target_compile_features(metal_target_device_test PRIVATE cxx_std_20)
  target_include_directories(metal_target_device_test PRIVATE "${PROJECT_SOURCE_DIR}/src")
  target_link_libraries(metal_target_device_test PRIVATE recomp_gfx SDL3::SDL3)
  add_test(NAME metal_target_device COMMAND metal_target_device_test)
  set_tests_properties(metal_target_device PROPERTIES SKIP_RETURN_CODE 77
    ENVIRONMENT "CFFIXED_USER_HOME=${CMAKE_CURRENT_BINARY_DIR}/metal_target_device_home")
endif()

# metal_prewarm_test: PrewarmCaches (gfx/prewarm.h) on a cache folder of
# its own: everything a game's recipes list built into the pipeline
# archive, and stopped soon when cancelled (skipped without a Metal
# device); macOS.
if(APPLE AND NOT RECOMP_IOS)
  add_executable(metal_prewarm_test metal_prewarm_test.mm)
  set_source_files_properties(metal_prewarm_test.mm PROPERTIES COMPILE_OPTIONS "-fobjc-arc;-std=c++20")
  target_link_libraries(metal_prewarm_test PRIVATE recomp_gfx recomp_hlsl "-framework Metal"
                        "-framework Foundation")
  add_test(NAME metal_prewarm COMMAND metal_prewarm_test)
  set_tests_properties(metal_prewarm PROPERTIES SKIP_RETURN_CODE 77)
endif()

# lift_flags_test: programs whose flags cross calls, returns, tail calls
# and indirect calls, lifted with the lifter's flag analysis and with
# every flag spilled (recomp_lift --flags-test), must behave the same;
# portable.
if(NOT RECOMP_IOS)
  set(_flags_forms "${CMAKE_CURRENT_BINARY_DIR}/lift_flags_forms.cpp")
  add_custom_command(OUTPUT "${_flags_forms}"
    COMMAND recomp_lift --flags-test "${_flags_forms}"
    DEPENDS recomp_lift
    COMMENT "Lifting the flag analysis test programs")
  add_executable(lift_flags_test lift_flags_test.cpp "${_flags_forms}")
  target_include_directories(lift_flags_test PRIVATE ${PROJECT_SOURCE_DIR}/src
                             ${CMAKE_CURRENT_SOURCE_DIR})
  target_link_libraries(lift_flags_test PRIVATE recomp_x87 recomp_image)
  target_compile_options(lift_flags_test PRIVATE -O1 -fno-strict-aliasing)
  add_test(NAME lift_flags COMMAND lift_flags_test)
endif()
