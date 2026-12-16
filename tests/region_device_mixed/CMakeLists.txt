add_reconverse_executable(region_device_mixed region_device_mixed.cpp)

# The sequence case's kernels (check_kernel.cu), in a CUDA or HIP build.
if(RECONVERSE_ENABLE_CUDA)
  enable_language(CUDA)
  target_sources(region_device_mixed PRIVATE check_kernel.cu)
  target_compile_definitions(region_device_mixed PRIVATE RDM_KERNEL=1)
elseif(RECONVERSE_ENABLE_HIP)
  enable_language(HIP)
  set_source_files_properties(check_kernel.cu PROPERTIES LANGUAGE HIP)
  target_sources(region_device_mixed PRIVATE check_kernel.cu)
  target_compile_definitions(region_device_mixed PRIVATE RDM_KERNEL=1)
endif()

# Every case under the mock device operations: one process of four PEs
# (origins on the owner's PE and on other PEs of its process); two
# processes of two PEs each with +ipc (the other process's origins copy
# through the mock's IPC mapping of the owner's region arena); and two
# processes without +ipc (the other process's origins put and get through
# the network: the mock's device memory is host memory, which LCI carries).
# The entries that use the network's one-sided transfers between processes
# (every expect=network entry, and nocounter and move with +ipc, whose
# region's destroy flushes because the region is registered with the
# network) need LCI: LCW has no one-sided transfers, and stages device puts
# and gets through host memory (the _nordma_2proc entries' path).
set(_cases mixed get nocounter two_regions refcount qd sequence local_order
    regcache flush noreg move stream_after)
foreach(_case ${_cases})
  add_test(NAME region_device_mixed_${_case}_1proc
    COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 1
            $<TARGET_FILE:region_device_mixed> ${_case} +pe 4)
  set_tests_properties(region_device_mixed_${_case}_1proc PROPERTIES
    PASS_REGULAR_EXPRESSION "${_case} PASS" TIMEOUT 120)
endforeach()
foreach(_case ${_cases} detach_all)
  if(NOT RECONVERSE_ENABLE_COMM_LCI2 AND _case MATCHES "^(nocounter|move)$")
    continue()
  endif()
  add_test(NAME region_device_mixed_${_case}_ipc_2proc
    COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2
            $<TARGET_FILE:region_device_mixed> ${_case} +pe 4 +ipc expect=ipc)
  set_tests_properties(region_device_mixed_${_case}_ipc_2proc PROPERTIES
    PASS_REGULAR_EXPRESSION "${_case} PASS" TIMEOUT 120)
endforeach()
if(RECONVERSE_ENABLE_COMM_LCI2)
  foreach(_case ${_cases} detach_all)
    add_test(NAME region_device_mixed_${_case}_net_2proc
      COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2
              $<TARGET_FILE:region_device_mixed> ${_case} +pe 4 expect=network
              +region_device_reg_cache 2)
    set_tests_properties(region_device_mixed_${_case}_net_2proc PROPERTIES
      PASS_REGULAR_EXPRESSION "${_case} PASS" TIMEOUT 120)
  endforeach()
endif()

# A host region, device sources on a stream, within one process (from
# another process such puts and gets return CMI_REGION_EUNSUPPORTED;
# region_device_local's remote case checks that).
add_test(NAME region_device_mixed_mixed_host_1proc
  COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 1
          $<TARGET_FILE:region_device_mixed> mixed region=host +pe 4)
set_tests_properties(region_device_mixed_mixed_host_1proc PROPERTIES
  PASS_REGULAR_EXPRESSION "mixed PASS" TIMEOUT 120)

# Other message orders, the emulated put with signal (a write, then a
# message: the shape of cxi), and a table with no flushRemoteWrites
# (no_flush: no flush counted).
foreach(_case mixed refcount)
  add_test(NAME region_device_mixed_${_case}_randomized_ipc_2proc
    COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2
            $<TARGET_FILE:region_device_mixed> ${_case} +pe 4 +ipc expect=ipc
            +randomized_msgq)
  set_tests_properties(region_device_mixed_${_case}_randomized_ipc_2proc
    PROPERTIES PASS_REGULAR_EXPRESSION "${_case} PASS" TIMEOUT 120)
endforeach()
if(RECONVERSE_ENABLE_COMM_LCI2)
  foreach(_case mixed refcount)
    add_test(NAME region_device_mixed_${_case}_randomized_net_2proc
      COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2
              $<TARGET_FILE:region_device_mixed> ${_case} +pe 4 expect=network
              +randomized_msgq)
    set_tests_properties(region_device_mixed_${_case}_randomized_net_2proc
      PROPERTIES PASS_REGULAR_EXPRESSION "${_case} PASS" TIMEOUT 120)
  endforeach()
  foreach(_case mixed sequence local_order flush get move)
    add_test(NAME region_device_mixed_${_case}_emulate_2proc
      COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2
              $<TARGET_FILE:region_device_mixed> ${_case} +pe 4 expect=network
              +lci_put_signal_emulate)
    set_tests_properties(region_device_mixed_${_case}_emulate_2proc PROPERTIES
      PASS_REGULAR_EXPRESSION "${_case} PASS" TIMEOUT 120)
  endforeach()
  foreach(_case mixed flush move nocounter)
    add_test(NAME region_device_mixed_${_case}_flush_off_2proc
      COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2
              $<TARGET_FILE:region_device_mixed> ${_case} +pe 4 expect=network
              no_flush)
    set_tests_properties(region_device_mixed_${_case}_flush_off_2proc PROPERTIES
      PASS_REGULAR_EXPRESSION "${_case} PASS" TIMEOUT 120)
  endforeach()

  # Three processes with +ipc, the opens of process 2 failing: process 1's
  # origins copy through IPC and process 2's go through the network, into one
  # counter.
  if(NOT WIN32)
    add_test(NAME region_device_mixed_mixed_paths_3proc
      COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 3
              $<TARGET_FILE:region_device_mixed> mixed +pe 6 +ipc open_fail=2
              expect=mixed_paths)
    set_tests_properties(region_device_mixed_mixed_paths_3proc PROPERTIES
      PASS_REGULAR_EXPRESSION "mixed PASS" TIMEOUT 120)

    # A device source freed, and allocated again over its address, while its
    # put through the network is in flight: the next put from that address
    # aborts. The output decides, as in region_counter_mixed's early tests.
    list(JOIN RECONVERSE_TEST_LAUNCHER " " _rdm_launcher)
    add_test(NAME region_device_mixed_freed_in_flight_2proc
      COMMAND sh -c "${_rdm_launcher} -n 2 $<TARGET_FILE:region_device_mixed> freed_in_flight +pe 2 expect=network 2>&1; true")
    set_tests_properties(region_device_mixed_freed_in_flight_2proc PROPERTIES
      PASS_REGULAR_EXPRESSION "CmiPut/CmiGet: the device allocation at [0-9a-fA-Fx]+ \\(4096 bytes\\) was freed while 1 device puts from it or gets into it to another process were in flight"
      FAIL_REGULAR_EXPRESSION "region_device_mixed [a-z_]+ FAIL" TIMEOUT 60)
  endif()
endif()

# Same-host origins that cannot take IPC go through the network, with one
# notice naming the reason; under +nordma (no one-sided transfers) their
# device puts and gets are staged through host memory; with neither path
# they get CMI_REGION_EUNSUPPORTED from every device put and get, hold no
# mapping and leave nothing in flight, and the owner's process's origins
# still feed the counter. The notice and the PASS line come from
# different processes, in either order (region_any_order, in
# region_counter_mixed's CMakeLists.txt).
set(_net "device puts and gets from process 1 to a device region of process 0 go through the network: ")
set(_refused "device puts and gets from process 1 to a device region of process 0 return CMI_REGION_EUNSUPPORTED: ")
set(_staged "device puts and gets from process 1 to a device region of process 0 are staged through host memory ")
function(region_device_notice_test name case notice expect)
  add_test(NAME region_device_mixed_${name}
    COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2
            $<TARGET_FILE:region_device_mixed> ${case} +pe 4 expect=${expect}
            ${ARGN})
  region_any_order(_pass "${notice}" "${case} PASS")
  set_tests_properties(region_device_mixed_${name} PROPERTIES TIMEOUT 120
    PASS_REGULAR_EXPRESSION "${_pass}")
endfunction()
if(NOT WIN32 AND RECONVERSE_ENABLE_COMM_LCI2)
  region_device_notice_test(mixed_noipc_2proc mixed
    "${_net}this process runs without \\+ipc" network)
  region_device_notice_test(mixed_no_ipc_ops_2proc mixed
    "${_net}this process's device operations have no IPC open" network
    +ipc no_ipc_ops)
  region_device_notice_test(mixed_open_fail_2proc mixed
    "${_net}the IPC open of the owner's allocation failed" network
    +ipc open_fail)
  region_device_notice_test(mixed_no_export_2proc mixed
    "${_net}the owner's device operations could not export" network
    +ipc no_export)
  region_device_notice_test(mixed_past_alloc_2proc mixed
    "${_net}the owner's device operations could not export" network
    +ipc past_alloc)
  region_device_notice_test(mixed_hide_device_2proc mixed
    "${_net}the owner's device is not visible to this process" network
    +ipc hide_device)
  region_device_notice_test(mixed_ipc_off_2proc mixed
    "${_net}\\+region_device_ipc off" network +ipc +region_device_ipc off)
  region_device_notice_test(sequence_noipc_2proc sequence
    "${_net}this process runs without \\+ipc" network)
  region_device_notice_test(detach_all_open_fail_2proc detach_all
    "${_net}the IPC open of the owner's allocation failed" network
    +ipc open_fail)
  # the network has no put with signal: gets through it, puts staged
  region_device_notice_test(mixed_no_put_signal_2proc mixed
    "device gets from process 1 to a device region of process 0 go through the network, and device puts are staged through host memory \\(the network has no put with signal\\): this process runs without \\+ipc"
    staged +lci_no_put_signal)
  foreach(_case sequence nocounter move local_order)
    add_test(NAME region_device_mixed_${_case}_no_put_signal_2proc
      COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2
              $<TARGET_FILE:region_device_mixed> ${_case} +pe 4 expect=staged
              +lci_no_put_signal)
    set_tests_properties(region_device_mixed_${_case}_no_put_signal_2proc
      PROPERTIES PASS_REGULAR_EXPRESSION "${_case} PASS" TIMEOUT 120)
  endforeach()
  # the owner's table has no staging members: a 0-byte put through the
  # network (a message) lands with no copy
  add_test(NAME region_device_mixed_mixed_no_stage_ops_owner_net_2proc
    COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2
            $<TARGET_FILE:region_device_mixed> mixed +pe 4 expect=network
            no_stage_ops_owner)
  set_tests_properties(region_device_mixed_mixed_no_stage_ops_owner_net_2proc
    PROPERTIES PASS_REGULAR_EXPRESSION "mixed PASS" TIMEOUT 120)
  # a table without allocationBase and allocationId has no network path for
  # device memory (under LCW the network's lack of one-sided transfers is
  # the reason given instead)
  region_device_notice_test(mixed_no_reg_ops_2proc mixed
    "${_refused}this process runs without \\+ipc.* the network path is missing: this process's device operations have no allocationBase or allocationId"
    fallback no_reg_ops)
  # device memory that cannot be registered is refused, with one notice
  region_device_notice_test(noreg_notice_2proc noreg
    "CmiPut from process 1: device memory at [0-9a-fx]+ \\(4096 bytes\\) cannot be registered with the network: the device operations' allocationId failed for it"
    network)
endif()
# Under +nordma no transfer between processes uses the network's one-sided
# transfers, on every backend: device puts and gets to the other process are
# staged through host memory (the test counts the pinned buffers' copies).
# Without the staging members in the origins' table they are refused; in
# the owner's, the first staged put aborts there.
if(NOT WIN32)
  foreach(_case ${_cases} detach_all staging_pool owner_hold)
    add_test(NAME region_device_mixed_${_case}_nordma_2proc
      COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2
              $<TARGET_FILE:region_device_mixed> ${_case} +pe 4 expect=staged
              +nordma)
    set_tests_properties(region_device_mixed_${_case}_nordma_2proc PROPERTIES
      PASS_REGULAR_EXPRESSION "${_case} PASS" TIMEOUT 120)
  endforeach()
  region_device_notice_test(mixed_staged_notice_2proc mixed
    "${_staged}\\(the network has no one-sided transfers\\): this process runs without \\+ipc"
    staged +nordma)
  region_device_notice_test(mixed_no_stage_ops_2proc mixed
    "${_refused}this process runs without \\+ipc.*, and the network path is missing: the network has no one-sided transfers, and this process's device operations have no allocPinned, freePinned or runtimeStream"
    fallback +nordma no_stage_ops)
  # LCW has no one-sided transfers: staged without +nordma (+backend lcw;
  # CI's LCW step also builds LCI2, the default backend)
  if(RECONVERSE_ENABLE_COMM_LCW)
    region_device_notice_test(mixed_lcw_2proc mixed
      "${_staged}\\(the network has no one-sided transfers\\): this process runs without \\+ipc"
      staged +backend lcw +lcw_backend auto)
    foreach(_case get staging_pool)
      add_test(NAME region_device_mixed_${_case}_lcw_2proc
        COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2
                $<TARGET_FILE:region_device_mixed> ${_case} +pe 4 expect=staged
                +backend lcw +lcw_backend auto)
      set_tests_properties(region_device_mixed_${_case}_lcw_2proc PROPERTIES
        PASS_REGULAR_EXPRESSION "${_case} PASS" TIMEOUT 120)
    endforeach()
  endif()
  list(JOIN RECONVERSE_TEST_LAUNCHER " " _rdm_launcher2)
  add_test(NAME region_device_mixed_no_stage_ops_owner_2proc
    COMMAND sh -c "${_rdm_launcher2} -n 2 $<TARGET_FILE:region_device_mixed> mixed +pe 4 expect=staged +nordma no_stage_ops_owner 2>&1; true")
  set_tests_properties(region_device_mixed_no_stage_ops_owner_2proc PROPERTIES
    PASS_REGULAR_EXPRESSION "CmiPut: a transfer from PE [0-9]+ staged through host memory reached a device region of PE 0, whose process's device operations have no allocPinned, freePinned or runtimeStream"
    FAIL_REGULAR_EXPRESSION "region_device_mixed [a-z_]+ FAIL" TIMEOUT 60)
  # a counter moved before a staged put into it landed lets the region's
  # destroy complete: the owner's copy's completion aborts
  add_test(NAME region_device_mixed_move_early_nordma_2proc
    COMMAND sh -c "${_rdm_launcher2} -n 2 $<TARGET_FILE:region_device_mixed> move_early +pe 4 expect=staged +nordma 2>&1; true")
  set_tests_properties(region_device_mixed_move_early_nordma_2proc PROPERTIES
    PASS_REGULAR_EXPRESSION "CmiPut: a put from PE [0-9]+ staged through host memory was copied into region slot [0-9]+ \\(generation [0-9]+\\) of PE 0 after the region's destroy had completed"
    FAIL_REGULAR_EXPRESSION "region_device_mixed [a-z_]+ FAIL" TIMEOUT 60)
endif()

# The CUDA or HIP operations (77: no device). Single process only: a
# multi-process CTest entry would need the site's launcher and GPU binding,
# which the by-hand runs give (doc/internals/persistent-family.md).
if(RECONVERSE_ENABLE_CUDA OR RECONVERSE_ENABLE_HIP)
  foreach(_case mixed get nocounter refcount qd sequence local_order regcache
          flush)
    add_test(NAME region_device_mixed_native_${_case}_pe2
             COMMAND region_device_mixed ${_case} native +pe 2)
    set_tests_properties(region_device_mixed_native_${_case}_pe2 PROPERTIES
      PASS_REGULAR_EXPRESSION "${_case} PASS" SKIP_RETURN_CODE 77 TIMEOUT 120)
  endforeach()
endif()
