add_reconverse_executable(region_device_local region_device_local.cpp)

# Every case under the mock device operations, in one process: one PE
# (origins on the owner's PE) and four.
set(_cases put rounds other_device local get nocounter actions qd batch256
    batch257 batch_fallback stream_change errors)
foreach(_case ${_cases})
  foreach(_pes 1 4)
    add_test(NAME region_device_local_${_case}_pe${_pes}
             COMMAND region_device_local ${_case} +pe ${_pes})
    set_tests_properties(region_device_local_${_case}_pe${_pes} PROPERTIES
      PASS_REGULAR_EXPRESSION "${_case} PASS" TIMEOUT 60)
  endforeach()
endforeach()

# Cases that end in CmiAbort: the output decides, as in
# region_counter_local.
function(region_device_abort_test name pattern)
  set(_test region_device_local_${name}_pe1)
  if(WIN32)
    add_test(NAME ${_test}
      COMMAND ${CMAKE_COMMAND} -DPROG=$<TARGET_FILE:region_device_local>
              "-DARGS=${name} +pe 1"
              -P ${PROJECT_SOURCE_DIR}/tests/run_and_capture.cmake)
  else()
    add_test(NAME ${_test}
      COMMAND sh -c "$<TARGET_FILE:region_device_local> ${name} +pe 1 2>&1; true")
  endif()
  set_tests_properties(${_test} PROPERTIES PASS_REGULAR_EXPRESSION "${pattern}"
    FAIL_REGULAR_EXPRESSION "region_device_local [a-z_]+ FAIL" TIMEOUT 30)
endfunction()

region_device_abort_test(wrong_device
  "CmiRegionCreate: [0-9a-fA-Fx]+ is memory of device 0, not of device 1")
region_device_abort_test(not_device
  "CmiRegionCreate: [0-9a-fA-Fx]+ is not device memory; pass CMI_MEM_HOST")
region_device_abort_test(device_as_host
  "CmiRegionCreate: [0-9a-fA-Fx]+ is memory of device 0; pass CMI_MEM_DEVICE")
region_device_abort_test(managed
  "CmiRegionCreate: [0-9a-fA-Fx]+ is managed \\(unified\\) memory, which device regions refuse")
region_device_abort_test(alloc_device
  "CmiRegionAlloc: could not allocate 64 bytes on device 5")
region_device_abort_test(no_ops
  "CmiRegionCreate: device memory and streams need device operations; call CmiRegionSetDeviceOps first")
region_device_abort_test(ops_change
  "CmiRegionSetDeviceOps: another table is in use by device regions or copies")
