file(READ "${PRECISE}" precise)
file(READ "${FAST}" fast)
if(NOT precise MATCHES "c\\.fault_pc = 0x4011A8u;" OR fast MATCHES "c\\.fault_")
  message(FATAL_ERROR "The return-jump stack read must publish a snapshot in precise mode only")
endif()

file(MAKE_DIRECTORY "${WORK}")
file(READ "${MANIFEST}" manifest)
function(check_manifest name directive diagnostic)
  string(REGEX REPLACE "return_jump 004011A8[^\r\n]*" "${directive}" contents "${manifest}")
  set(test_manifest "${WORK}/${name}.manifest")
  file(WRITE "${test_manifest}" "${contents}")
  execute_process(COMMAND "${LIFTER}" --exe "${IMAGE}" --symbols "${SYMBOLS}"
      --manifest "${test_manifest}" --out "${WORK}/${name}"
    RESULT_VARIABLE result ERROR_VARIABLE error TIMEOUT 15)
  if(NOT result STREQUAL "1" OR NOT error MATCHES "${diagnostic}")
    message(FATAL_ERROR "${name}: expected ${diagnostic}; got ${result}\n${error}")
  endif()
endfunction()

check_manifest(empty "return_jump 004011A8" "needs return addresses")
foreach(target IN ITEMS ",00401177" "00401177," "00401177,,0040117F"
    "00401177,0040117G" "00401177 0040117F" "00401177,100000000")
  check_manifest(malformed "return_jump 004011A8 ${target}" "invalid return_jump return address")
endforeach()
check_manifest(duplicate "return_jump 004011A8 00401177,0x00401177"
  "duplicate return_jump return address")
check_manifest(outside "return_jump 004011A8 00401177,00406000"
  "return_jump return address must decode in scoped code")
check_manifest(truncated "return_jump 004011A8 00401177,004011AC"
  "return_jump return address must decode in scoped code")
check_manifest(wrong_operand "return_jump 004011A8 00401177,0040117F\ncode_bytes 004011A8 FF6424FE"
  "return_jump requires JMP dword ptr")
check_manifest(conflict "return_jump 004011A8 00401177,0040117F\nresume 004011A8"
  "return_jump conflicts with another branch directive")
check_manifest(call_list "call_continuation 004011A8 00401177,0040117F"
  "call_continuation needs one return address")
