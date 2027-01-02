add_reconverse_executable(region_device_local region_device_local.cpp)

# Every case under the mock device operations, in one process: one PE
# (origins on the owner's PE) and four.
set(_cases put rounds other_device local get nocounter actions qd batch256
    batch257 stream_change stream_order detach_inflight detach_inflight_create
    detach_inflight_all mixed_batch null_two_devices zero_dev errors notify)
foreach(_case ${_cases})
  foreach(_pes 1 4)
    add_test(NAME region_device_local_${_case}_pe${_pes}
             COMMAND region_device_local ${_case} +pe ${_pes})
    set_tests_properties(region_device_local_${_case}_pe${_pes} PROPERTIES
      PASS_REGULAR_EXPRESSION "${_case} PASS" TIMEOUT 60)
  endforeach()
endforeach()

# Other message orders: the randomized queue and the original scheduler.
foreach(_case local qd stream_change detach_inflight detach_inflight_create
        detach_inflight_all notify)
  foreach(_sched randomized_msgq old-scheduler)
    add_test(NAME region_device_local_${_case}_${_sched}_pe4
             COMMAND region_device_local ${_case} +pe 4 +${_sched})
    set_tests_properties(region_device_local_${_case}_${_sched}_pe4 PROPERTIES
      PASS_REGULAR_EXPRESSION "${_case} PASS" TIMEOUT 60)
  endforeach()
endforeach()

# Two processes: device targets and streams from the other process, through
# the network, from a host peer (+ipc), and staged through host memory
# (+nordma).
add_test(NAME region_device_local_remote_2proc
  COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2
          $<TARGET_FILE:region_device_local> remote +pe 4)
add_test(NAME region_device_local_remote_ipc_2proc
  COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2
          $<TARGET_FILE:region_device_local> remote +pe 4 +ipc)
add_test(NAME region_device_local_remote_nordma_2proc
  COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2
          $<TARGET_FILE:region_device_local> remote +pe 4 +nordma)
set_tests_properties(region_device_local_remote_2proc
  region_device_local_remote_ipc_2proc region_device_local_remote_nordma_2proc
  PROPERTIES
  PASS_REGULAR_EXPRESSION "remote PASS" TIMEOUT 120)

# The CUDA or HIP operations, on a node with two devices (77: skipped).
if(RECONVERSE_ENABLE_CUDA OR RECONVERSE_ENABLE_HIP)
  foreach(_case put other_device get local stream_order stream_change
          mixed_batch detach_inflight stream_dev1 null_two_devices notify)
    add_test(NAME region_device_local_native_${_case}_pe2
             COMMAND region_device_local ${_case} native +pe 2)
    set_tests_properties(region_device_local_native_${_case}_pe2 PROPERTIES
      PASS_REGULAR_EXPRESSION "${_case} PASS" SKIP_RETURN_CODE 77 TIMEOUT 120)
  endforeach()
endif()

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
  "CmiRegionCreate: [0-9a-fA-Fx]+ is managed \\(unified\\) memory, which regions refuse")
region_device_abort_test(managed_host
  "CmiRegionCreate: [0-9a-fA-Fx]+ is managed \\(unified\\) memory, which regions refuse")
region_device_abort_test(past_alloc
  "CmiRegionCreate: [0-9a-fA-Fx]+ is not device memory; pass CMI_MEM_HOST")
region_device_abort_test(alloc_device
  "CmiRegionAlloc: could not allocate 64 bytes on device 5")
region_device_abort_test(no_ops
  "CmiRegionCreate: device memory and streams need device operations; call CmiRegionSetDeviceOps first")
region_device_abort_test(no_ops_stream
  "CmiPut: device memory and streams need device operations; call CmiRegionSetDeviceOps first")
region_device_abort_test(notify_no_ops
  "CmiDeviceCopyNotify: device memory and streams need device operations; call CmiRegionSetDeviceOps first")
region_device_abort_test(copy_fails
  "CmiPut: a device copy of 64 bytes from [0-9a-fA-Fx]+ to [0-9a-fA-Fx]+ on stream [0-9a-fA-Fx()nil]+ failed")
region_device_abort_test(ops_change
  "CmiRegionSetDeviceOps: another table is installed already")
region_device_abort_test(no_stage_members
  "CmiRegionSetDeviceOps: the table needs pointerDevice, copyAsync, onComplete, allocDevice, freeDevice, allocPinned, freePinned and runtimeStream")
if(RECONVERSE_REGION_CHECKS)
  region_device_abort_test(device_src_host
    "CmiPut: src [0-9a-fA-Fx]+ is memory of device 0; with a host region, device memory needs a stream")
  region_device_abort_test(device_dst_host
    "CmiGet: dst [0-9a-fA-Fx]+ is memory of device 1; with a host region, device memory needs a stream")
endif()
