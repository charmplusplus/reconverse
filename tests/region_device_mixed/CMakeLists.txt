add_reconverse_executable(region_device_mixed region_device_mixed.cpp)

# Every case under the mock device operations: one process of four PEs
# (origins on the owner's PE and on other PEs of its process), and two
# processes of two PEs each with +ipc (the other process's origins copy
# through the mock's IPC mapping of the owner's region arena).
set(_cases mixed get nocounter two_regions refcount qd sequence)
foreach(_case ${_cases})
  add_test(NAME region_device_mixed_${_case}_1proc
    COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 1
            $<TARGET_FILE:region_device_mixed> ${_case} +pe 4)
  set_tests_properties(region_device_mixed_${_case}_1proc PROPERTIES
    PASS_REGULAR_EXPRESSION "${_case} PASS" TIMEOUT 120)
endforeach()
foreach(_case ${_cases} detach_all)
  add_test(NAME region_device_mixed_${_case}_ipc_2proc
    COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2
            $<TARGET_FILE:region_device_mixed> ${_case} +pe 4 +ipc expect=ipc)
  set_tests_properties(region_device_mixed_${_case}_ipc_2proc PROPERTIES
    PASS_REGULAR_EXPRESSION "${_case} PASS" TIMEOUT 120)
endforeach()

# A host region, device sources on a stream, within one process (from a
# host peer such puts and gets return CMI_REGION_EUNSUPPORTED;
# region_device_local's remote case checks that).
add_test(NAME region_device_mixed_mixed_host_1proc
  COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 1
          $<TARGET_FILE:region_device_mixed> mixed region=host +pe 4)
set_tests_properties(region_device_mixed_mixed_host_1proc PROPERTIES
  PASS_REGULAR_EXPRESSION "mixed PASS" TIMEOUT 120)

# Other message orders.
foreach(_case mixed refcount)
  add_test(NAME region_device_mixed_${_case}_randomized_ipc_2proc
    COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2
            $<TARGET_FILE:region_device_mixed> ${_case} +pe 4 +ipc expect=ipc
            +randomized_msgq)
  set_tests_properties(region_device_mixed_${_case}_randomized_ipc_2proc
    PROPERTIES PASS_REGULAR_EXPRESSION "${_case} PASS" TIMEOUT 120)
endforeach()

# The fallback: the other process's origins get CMI_REGION_EUNSUPPORTED
# from every device put and get, hold no mapping and leave nothing in
# flight, and the process prints one notice naming the reason; the owner's
# process's origins still feed the counter. The notice and the PASS line
# come from different processes, in either order (region_any_order, in
# region_counter_mixed's CMakeLists.txt).
set(_notice "device puts and gets from process 1 to a device region of process 0 return CMI_REGION_EUNSUPPORTED: ")
function(region_device_fallback_test name case reason)
  add_test(NAME region_device_mixed_${name}
    COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2
            $<TARGET_FILE:region_device_mixed> ${case} +pe 4 expect=fallback
            ${ARGN})
  region_any_order(_pass "${_notice}${reason}" "${case} PASS")
  set_tests_properties(region_device_mixed_${name} PROPERTIES TIMEOUT 120
    PASS_REGULAR_EXPRESSION "${_pass}")
endfunction()
if(NOT WIN32)
  region_device_fallback_test(mixed_noipc_2proc mixed
    "this process runs without \\+ipc")
  region_device_fallback_test(mixed_no_ipc_ops_2proc mixed
    "this process's device operations have no IPC open" +ipc no_ipc_ops)
  region_device_fallback_test(mixed_open_fail_2proc mixed
    "the IPC open of the owner's allocation failed" +ipc open_fail)
  region_device_fallback_test(mixed_no_export_2proc mixed
    "the owner's device operations could not export" +ipc no_export)
  region_device_fallback_test(mixed_past_alloc_2proc mixed
    "the owner's device operations could not export" +ipc past_alloc)
  region_device_fallback_test(mixed_hide_device_2proc mixed
    "the owner's device is not visible to this process" +ipc hide_device)
  region_device_fallback_test(sequence_noipc_2proc sequence
    "this process runs without \\+ipc")
  region_device_fallback_test(detach_all_open_fail_2proc detach_all
    "the IPC open of the owner's allocation failed" +ipc open_fail)
endif()

# The CUDA or HIP operations (77: no device). Single process only: a
# multi-process CTest entry would need the site's launcher and GPU binding,
# which the by-hand runs give (doc/internals/persistent-family.md).
if(RECONVERSE_ENABLE_CUDA OR RECONVERSE_ENABLE_HIP)
  foreach(_case mixed get nocounter refcount qd sequence)
    add_test(NAME region_device_mixed_native_${_case}_pe2
             COMMAND region_device_mixed ${_case} native +pe 2)
    set_tests_properties(region_device_mixed_native_${_case}_pe2 PROPERTIES
      PASS_REGULAR_EXPRESSION "${_case} PASS" SKIP_RETURN_CODE 77 TIMEOUT 120)
  endforeach()
endif()
