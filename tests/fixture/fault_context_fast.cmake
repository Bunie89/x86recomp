file(READ "${GENERATED}" source)
if(source MATCHES "c\\.fault_" OR source MATCHES "atomic_signal_fence")
  message(FATAL_ERROR "Fast lifted code still publishes fault snapshots")
endif()
execute_process(COMMAND "${LAUNCHER}" "${IMAGE}"
  RESULT_VARIABLE status OUTPUT_VARIABLE out ERROR_VARIABLE err)
if(NOT status STREQUAL "4" OR NOT err MATCHES "FATAL: .*guest memory fault")
  message(FATAL_ERROR "Fast mode should terminate on a guest access violation: ${status}\n${out}\n${err}")
endif()
