execute_process(COMMAND "${COMPAT}" --exe "${IMAGE}" --hle-manifest "${MANIFEST}"
  RESULT_VARIABLE result OUTPUT_VARIABLE report ERROR_VARIABLE error)
if(NOT result STREQUAL "0" OR
   NOT report MATCHES "d3dx9_35\\.dll!D3DXCompileShader[ \t]+handler-x86")
  message(FATAL_ERROR "Expected a compatible image: ${result}\n${report}\n${error}")
endif()

set(empty_manifest "${CMAKE_CURRENT_BINARY_DIR}/compat-empty-manifest.tsv")
file(WRITE "${empty_manifest}" "recomp-hle-manifest\t1\n")
execute_process(COMMAND "${COMPAT}" --exe "${IMAGE}" --hle-manifest "${empty_manifest}" --json
  RESULT_VARIABLE result OUTPUT_VARIABLE json)
string(JSON architecture GET "${json}" architecture)
string(JSON count LENGTH "${json}" imports)
string(JSON unavailable GET "${json}" unavailable_count)
string(JSON first_available GET "${json}" imports 0 available)
if(NOT result STREQUAL "1" OR NOT architecture STREQUAL "i386" OR
   count LESS 1 OR NOT unavailable EQUAL count OR first_available)
  message(FATAL_ERROR "Expected a JSON report of unavailable imports: ${result}\n${json}")
endif()
execute_process(COMMAND "${COMPAT}" --exe "${IMAGE}" --hle-manifest "${empty_manifest}"
  RESULT_VARIABLE result OUTPUT_VARIABLE report)
if(NOT result STREQUAL "1" OR NOT report MATCHES "kernel32\\.dll!ExitProcess[ \t]+missing")
  message(FATAL_ERROR "Expected missing handlers: ${result}\n${report}")
endif()

execute_process(COMMAND "${COMPAT}" --exe "${empty_manifest}" --hle-manifest "${MANIFEST}"
  RESULT_VARIABLE result ERROR_VARIABLE error)
file(REMOVE "${empty_manifest}")
if(NOT result STREQUAL "2" OR NOT error MATCHES "invalid or truncated PE")
  message(FATAL_ERROR "Expected a PE input error: ${result}\n${error}")
endif()

set(diagnostics "${CMAKE_CURRENT_BINARY_DIR}/compat-lift-diagnostics.tsv")
file(WRITE "${diagnostics}" "recomp-lift-diagnostics\t1\nunsupported\t0x401000\tinsb\nindirect\t0x401002\tindexed-memory\n")
execute_process(COMMAND "${COMPAT}" --exe "${IMAGE}" --hle-manifest "${MANIFEST}"
  --lift-diagnostics "${diagnostics}" --json RESULT_VARIABLE result OUTPUT_VARIABLE json)
file(REMOVE "${diagnostics}")
string(JSON mnemonic GET "${json}" unsupported_instructions 0 mnemonic)
string(JSON jump_kind GET "${json}" unresolved_indirect_jumps 0 kind)
if(NOT result STREQUAL "1" OR NOT mnemonic STREQUAL "insb" OR
   NOT jump_kind STREQUAL "indexed-memory")
  message(FATAL_ERROR "Expected lift diagnostics: ${result}\n${json}")
endif()
