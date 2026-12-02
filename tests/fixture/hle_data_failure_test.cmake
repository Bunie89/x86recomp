# Runs the data-export failure scenario and checks both the fatal exit code
# and the diagnostic: the export was registered by the real companion, its
# initializer threw, and the runtime named the failing export.
if(NOT DEFINED EXE)
  message(FATAL_ERROR "EXE is not set")
endif()

execute_process(
  COMMAND "${EXE}" data-fail
  RESULT_VARIABLE result
  OUTPUT_VARIABLE out
  ERROR_VARIABLE err)

if(NOT result EQUAL 3)
  message(FATAL_ERROR
    "expected exit code 3 (FatalF), got ${result}\n"
    "stdout:\n${out}\nstderr:\n${err}")
endif()

if(NOT err MATCHES "data export registered: 1")
  message(FATAL_ERROR
    "the data export was not published before first use\nstderr:\n${err}")
endif()

if(NOT err MATCHES
    "FATAL: data export xinput1_3\\.dll!HleFixtureDataFailData: initialization failed: hle fixture data initialization failed")
  message(FATAL_ERROR
    "the fatal diagnostic does not name the failed data export\nstderr:\n${err}")
endif()
