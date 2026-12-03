execute_process(COMMAND "${COMPAT}" --exe "${IMAGE}" --hle-manifest "${MANIFEST}"
  RESULT_VARIABLE result OUTPUT_VARIABLE report ERROR_VARIABLE error)
if(NOT result STREQUAL "0" OR
   NOT report MATCHES "d3dx9_35\\.dll!D3DXCompileShader[ \t]+handler-x86")
  message(FATAL_ERROR "Expected a compatible image: ${result}\n${report}\n${error}")
endif()

set(empty_manifest "${CMAKE_CURRENT_BINARY_DIR}/compat-empty-manifest.tsv")
file(WRITE "${empty_manifest}" "recomp-hle-manifest\t1\n")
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
