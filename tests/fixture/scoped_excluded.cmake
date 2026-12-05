execute_process(COMMAND "${LAUNCHER}" "${IMAGE}" excluded
  RESULT_VARIABLE result ERROR_VARIABLE diagnostics TIMEOUT 15)
if(NOT result EQUAL 3 OR NOT diagnostics MATCHES "00406010")
  message(FATAL_ERROR "Expected the excluded target to terminate with address 00406010 (${result})\n${diagnostics}")
endif()

execute_process(COMMAND "${LAUNCHER}" "${IMAGE}" changed_bytes
  RESULT_VARIABLE result ERROR_VARIABLE diagnostics TIMEOUT 15)
if(NOT result EQUAL 3 OR NOT diagnostics MATCHES "at 00401085: active bytes differ")
  message(FATAL_ERROR "Expected rewritten code to stop at its changed instruction (${result})\n${diagnostics}")
endif()

execute_process(COMMAND "${LAUNCHER}" "${IMAGE}" changed_continuation
  RESULT_VARIABLE result ERROR_VARIABLE diagnostics TIMEOUT 15)
if(NOT result EQUAL 3 OR NOT diagnostics MATCHES "at 004010A8: stacked return differs")
  message(FATAL_ERROR "Expected a mismatched call continuation (${result})\n${diagnostics}")
endif()

execute_process(COMMAND "${LAUNCHER}" "${IMAGE}" changed_return_jump
  RESULT_VARIABLE result ERROR_VARIABLE diagnostics TIMEOUT 15)
if(NOT result EQUAL 3 OR NOT diagnostics MATCHES "at 00401130: return target differs")
  message(FATAL_ERROR "Expected a mismatched return jump (${result})\n${diagnostics}")
endif()

execute_process(COMMAND "${LAUNCHER}" "${IMAGE}" changed_multi_return_jump
  RESULT_VARIABLE result ERROR_VARIABLE diagnostics TIMEOUT 15)
if(NOT result EQUAL 3 OR NOT diagnostics MATCHES "at 004011A8: return target differs")
  message(FATAL_ERROR "Expected an unlisted destination in scoped code to fail (${result})\n${diagnostics}")
endif()
