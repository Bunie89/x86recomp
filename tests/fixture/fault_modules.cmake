set(root "${CMAKE_CURRENT_BINARY_DIR}/fixture-fault_modules")
foreach(module exe dll)
  file(MAKE_DIRECTORY "${root}/${module}-symbols")
  foreach(name functions jumptables)
    file(CONFIGURE OUTPUT "${root}/${module}-symbols/${name}.tsv" CONTENT "header\n")
  endforeach()
endforeach()
file(CONFIGURE OUTPUT "${root}/exe-symbols/exports.tsv" CONTENT "header\n")
file(CONFIGURE OUTPUT "${root}/dll-symbols/exports.tsv"
  CONTENT "va\tkind\tmangled\tdemangled\n60001000\tfunc\tReadPage\tReadPage\n")
file(CONFIGURE OUTPUT "${root}/empty.manifest" CONTENT "")
set(image "${root}/fault_modules.exe")
set(dll "${root}/fault_module.dll")
add_custom_command(OUTPUT "${image}" "${dll}"
  COMMAND "${CMAKE_COMMAND}" -E env "PATH=${RECOMP_I686_BIN};$ENV{PATH}"
    "${RECOMP_I686_CC}" -m32 -nostdlib -O2 "-Wl,--entry,_entry"
    -o "${image}" "${CMAKE_CURRENT_SOURCE_DIR}/fixture/fault_modules.c" -lkernel32
  COMMAND "${CMAKE_COMMAND}" -E env "PATH=${RECOMP_I686_BIN};$ENV{PATH}"
    "${RECOMP_I686_CC}" -m32 -nostdlib -O2 -shared "-Wl,--entry,0" "-Wl,--image-base,0x60000000"
    -o "${dll}" "${CMAKE_CURRENT_SOURCE_DIR}/fixture/fault_module.c"
  DEPENDS fixture/fault_modules.c fixture/fault_module.c
  VERBATIM)

foreach(mode precise fast)
  set(generated "${root}/${mode}")
  set(units "${generated}/gen_000.cpp" "${generated}/gen_fault_module_000.cpp" "${generated}/table.cpp")
  add_custom_command(OUTPUT ${units}
    BYPRODUCTS "${generated}/lift_report.txt"
    COMMAND "${CMAKE_COMMAND}" -E env "PATH=$<TARGET_FILE_DIR:recomp_image>;$ENV{PATH}"
      "$<TARGET_FILE:recomp_lift>" --exe "${image}" --symbols "${root}/exe-symbols"
      --manifest "${root}/empty.manifest" --module "${dll}" --symbols "${root}/dll-symbols"
      --manifest "${root}/empty.manifest" --fault-context "${mode}" --out "${generated}"
    DEPENDS recomp_lift "${image}" "${dll}" "${root}/empty.manifest" "${root}/dll-symbols/exports.tsv"
    VERBATIM)
  recomp_add_lifted(fault_modules_${mode}_lifted "${generated}" SOURCES ${units})
  add_executable(fault_modules_${mode}_launcher fixture/fault_modules_launcher.cpp
    $<TARGET_OBJECTS:fault_modules_${mode}_lifted>)
  target_link_libraries(fault_modules_${mode}_launcher PRIVATE recomp_runtime)
  add_test(NAME runtime_fault_modules_${mode}
    COMMAND "${CMAKE_COMMAND}" "-DLAUNCHER=$<TARGET_FILE:fault_modules_${mode}_launcher>"
      "-DIMAGE=${image}" "-DOUTPUT_DIR=${generated}" "-DMODE=${mode}"
      -P "${CMAKE_CURRENT_SOURCE_DIR}/fixture/check_fault_modules.cmake")
  set_tests_properties(runtime_fault_modules_${mode} PROPERTIES TIMEOUT 15
    ENVIRONMENT_MODIFICATION "PATH=path_list_prepend:$<TARGET_FILE_DIR:recomp_runtime>")
endforeach()
