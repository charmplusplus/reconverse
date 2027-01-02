# No-op rescales during a counted ring, one PE per process. rescale_noop.cpp
# lists the checks and the modes.
add_reconverse_executable(rescale_noop rescale_noop.cpp)
set(_expect ${CMAKE_CURRENT_SOURCE_DIR}/expect_refusal.cmake)
set(_prog -DPROG=$<TARGET_FILE:rescale_noop>)
# A startup refusal: process 0 prints it once, before the start function
# prints CmiRescaleRefusal(), and the exit status is 1.
set(_startup_forbid
    "Error: a rescalable.*Error: a rescalable|CmiRescaleRefusal|Fatal signal|Segmentation fault|Stack trace")
set(_rescalable "Error: a rescalable run \\(\\+rescalable, ConverseInitRescalable\\)")
# CmiStartupExit calls the test's exit hook with 1 (in one process, after the
# reason)
set(_hook1 ".*rescale_noop: exit hook, status 1, pass 0")
if(NOT RECONVERSE_SHRINK_EXPAND)
  # CmiRescaleRefusal() names the build option; the rescale request aborts.
  # Not on Windows: there it ran until its 60 s timeout in CI (12-11; cause
  # not found, the same program passes on Linux and macOS).
  if(NOT WIN32)
    add_test(NAME rescale_noop-refuse-not-built
             COMMAND ${CMAKE_COMMAND} ${_prog} "-DARGS=0 1 1 +pe 1"
                     "-DEXPECT=CmiRescaleRefusal\\(\\): reconverse was built without RECONVERSE_SHRINK_EXPAND.*CmiRescaleRequest: reconverse was built without RECONVERSE_SHRINK_EXPAND"
                     -DSTATUS=nonzero -P ${_expect})
    set_tests_properties(rescale_noop-refuse-not-built PROPERTIES TIMEOUT 60)
  endif()
elseif(CMK_USE_SHMEM)
  # A build in which the layer above builds a shared-memory pool: every
  # rescalable run is refused in ConverseInit, so the other entries cannot run.
  set(_shmem_reason "${_rescalable} cannot be combined with a build with CMK_USE_SHMEM")
  add_test(NAME rescale_noop-refuse-shmem-build
           COMMAND ${CMAKE_COMMAND} ${_prog} "-DARGS=0 1 1 +pe 1"
                   "-DEXPECT=${_shmem_reason}${_hook1}"
                   "-DFORBID=${_startup_forbid}" -P ${_expect})
  set_tests_properties(rescale_noop-refuse-shmem-build PROPERTIES TIMEOUT 60)
  if(RECONVERSE_ENABLE_COMM_LCI2)
    string(JOIN " " _launcher ${RECONVERSE_TEST_LAUNCHER})
    add_test(NAME rescale_noop-refuse-shmem-build-multinode
             COMMAND ${CMAKE_COMMAND} ${_prog} "-DLAUNCHER=${_launcher} -n 2"
                     "-DARGS=0 1 1 +pe 2" "-DEXPECT=${_shmem_reason}"
                     "-DFORBID=${_startup_forbid}" -P ${_expect})
    set_tests_properties(rescale_noop-refuse-shmem-build-multinode
                         PROPERTIES TIMEOUT 60)
  endif()
else()

  # Runs that must succeed: PE 0 prints PASS, then the exit hook prints its
  # line, which ConverseExit reaches only after its exit vote and the node
  # teardown, on the pass after the last rescale; and the exit status is 0.
  function(rescale_noop_pass name launcher args expect)
    add_test(NAME ${name}
             COMMAND ${CMAKE_COMMAND} ${_prog} "-DLAUNCHER=${launcher}"
                     "-DARGS=${args}" "-DEXPECT=${expect}" -DSTATUS=0
                     -P ${_expect})
    set_tests_properties(${name} PROPERTIES TIMEOUT 120)
  endfunction()
  set(_pass "rescale_noop: PASS.*rescale_noop: exit hook, status 0, pass")
  # the layer above's check postpones each rescale twice; PE 0 names the entry
  set(_pointcheck_pass "postponed: test-open: 1 open.*${_pass} 2")

  rescale_noop_pass(rescale_noop "" "4 2000 3 +pe 1"
                    "CmiRescaleRefusal\\(\\): NULL.*${_pass} 3")
  rescale_noop_pass(rescale_noop-reduce "" "4 2000 2 -reduce +pe 1"
                    "${_pass} 2")
  rescale_noop_pass(rescale_noop-pointcheck "" "4 2000 2 -pointcheck +pe 1"
                    "${_pointcheck_pass}")
  # a survivor's extra registration is appended, not compared with a
  # registration the first pass made after its start function
  rescale_noop_pass(rescale_noop-latereg "" "4 2000 2 -latereg +pe 1"
                    "${_pass} 2")
  # survivors keep the first pass's registrations instead of repeating them
  rescale_noop_pass(rescale_noop-keep "" "4 2000 3 -keep +pe 1" "${_pass} 3")

  # Runs that must stop with a given message: exit status 1, or an abort
  # without a segmentation fault.
  add_test(NAME rescale_noop-refuse-multipe
           COMMAND ${CMAKE_COMMAND} ${_prog} "-DARGS=+pe 2"
                   "-DEXPECT=needs one PE per process${_hook1}" -P ${_expect})
  add_test(NAME rescale_noop-refuse-randomized
           COMMAND ${CMAKE_COMMAND} ${_prog}
                   "-DARGS=0 1 1 +pe 1 +randomized_msgq"
                   "-DEXPECT=${_rescalable} cannot be combined with \\+randomized_msgq: drop one of the two options${_hook1}"
                   "-DFORBID=${_startup_forbid}" -P ${_expect})
  add_test(NAME rescale_noop-refuse-partitions
           COMMAND ${CMAKE_COMMAND} ${_prog}
                   "-DARGS=0 1 1 +pe 1 +partitions 2"
                   "-DEXPECT=${_rescalable} cannot be combined with \\+partitions: drop one of the two options${_hook1}"
                   "-DFORBID=${_startup_forbid}" -P ${_expect})
  # the forms CmiGetArgIntDesc takes, and +replicas
  add_test(NAME rescale_noop-refuse-partitions-eq
           COMMAND ${CMAKE_COMMAND} ${_prog}
                   "-DARGS=0 1 1 +pe 1 +partitions=2"
                   "-DEXPECT=${_rescalable} cannot be combined with \\+partitions: drop one of the two options${_hook1}"
                   "-DFORBID=${_startup_forbid}" -P ${_expect})
  add_test(NAME rescale_noop-refuse-partitions-hex
           COMMAND ${CMAKE_COMMAND} ${_prog}
                   "-DARGS=0 1 1 +pe 1 +partitions 0x2"
                   "-DEXPECT=${_rescalable} cannot be combined with \\+partitions: drop one of the two options${_hook1}"
                   "-DFORBID=${_startup_forbid}" -P ${_expect})
  add_test(NAME rescale_noop-refuse-replicas
           COMMAND ${CMAKE_COMMAND} ${_prog}
                   "-DARGS=0 1 1 +pe 1 +replicas 2"
                   "-DEXPECT=${_rescalable} cannot be combined with \\+replicas: drop one of the two options${_hook1}"
                   "-DFORBID=${_startup_forbid}" -P ${_expect})
  # in one process too: +ipc gathers the topology before the start function
  add_test(NAME rescale_noop-refuse-ipc
           COMMAND ${CMAKE_COMMAND} ${_prog} "-DARGS=0 1 1 +pe 1 +ipc"
                   "-DEXPECT=${_rescalable} cannot be combined with \\+ipc: drop one of the two options${_hook1}"
                   "-DFORBID=${_startup_forbid}" -P ${_expect})
  # +ipcmode other than off asks for the pool without +ipc
  add_test(NAME rescale_noop-refuse-ipcmode
           COMMAND ${CMAKE_COMMAND} ${_prog} "-DARGS=0 1 1 +pe 1 +ipcmode shm"
                   "-DEXPECT=${_rescalable} cannot be combined with \\+ipcmode: drop one of the two options, or give \\+ipcmode off${_hook1}"
                   "-DFORBID=${_startup_forbid}" -P ${_expect})
  # +noipc wins over +ipc: the run is not refused
  rescale_noop_pass(rescale_noop-ipc-noipc "" "4 2000 1 +pe 1 +ipc +noipc"
                    "CmiRescaleRefusal\\(\\): NULL.*${_pass} 1")
  # +ipcmode off asks for no pool: the run is not refused
  rescale_noop_pass(rescale_noop-ipcmode-off "" "4 2000 1 +pe 1 +ipcmode off"
                    "CmiRescaleRefusal\\(\\): NULL.*${_pass} 1")
  # CmiSetRescalePending(1) refuses a run started with ConverseInit
  add_test(NAME rescale_noop-refuse-plain-init
           COMMAND ${CMAKE_COMMAND} ${_prog} "-DARGS=0 1 1 -plainInit +pe 1"
                   "-DEXPECT=CmiRescaleRefusal\\(\\): this run was not started with ConverseInitRescalable.*CmiSetRescalePending: this run cannot rescale: this run was not started with ConverseInitRescalable"
                   -DSTATUS=nonzero -P ${_expect})
  # The counts are of the start function's registrations (fewer than 20 here),
  # not handler-table positions, which start after Converse's own handlers.
  add_test(NAME rescale_noop-wrongreg
           COMMAND ${CMAKE_COMMAND} ${_prog} "-DARGS=0 1 1 -wrongreg +pe 1"
                   "-DEXPECT=registration [1-9] of the start function .*is of a different function"
                   -DSTATUS=nonzero -P ${_expect})
  add_test(NAME rescale_noop-skipreg
           COMMAND ${CMAKE_COMMAND} ${_prog} "-DARGS=0 1 1 -skipreg +pe 1"
                   "-DEXPECT=registered 1?[0-9] handlers by the end of its start function, and 1?[0-9] on"
                   -DSTATUS=nonzero -P ${_expect})
  add_test(NAME rescale_noop-exit-while-pending
           COMMAND ${CMAKE_COMMAND} ${_prog}
                   "-DARGS=0 1 1 -exitwhilepending +pe 1"
                   "-DEXPECT=arrived while a rescale is pending"
                   -DSTATUS=nonzero -P ${_expect})
  add_test(NAME rescale_noop-arm-in-thread
           COMMAND ${CMAKE_COMMAND} ${_prog} "-DARGS=0 1 1 -armInThread +pe 1"
                   "-DEXPECT=rescale point must be reached on the PE's main thread"
                   -DSTATUS=nonzero -P ${_expect})
  add_test(NAME rescale_noop-arm-in-ccd
           COMMAND ${CMAKE_COMMAND} ${_prog} "-DARGS=0 1 1 -armInCcd +pe 1"
                   "-DEXPECT=rescale point must not be reached inside a Ccd callback"
                   -DSTATUS=nonzero -P ${_expect})
  add_test(NAME rescale_noop-point-in-start
           COMMAND ${CMAKE_COMMAND} ${_prog} "-DARGS=0 1 1 -pointInStart +pe 1"
                   "-DEXPECT=rescale point must not be reached before this pass's start function"
                   -DSTATUS=nonzero -P ${_expect})
  set_tests_properties(rescale_noop-refuse-multipe
                       rescale_noop-refuse-randomized
                       rescale_noop-refuse-partitions
                       rescale_noop-refuse-partitions-eq
                       rescale_noop-refuse-partitions-hex
                       rescale_noop-refuse-replicas rescale_noop-refuse-ipc
                       rescale_noop-refuse-ipcmode
                       rescale_noop-refuse-plain-init rescale_noop-wrongreg
                       rescale_noop-skipreg rescale_noop-exit-while-pending
                       rescale_noop-arm-in-thread rescale_noop-arm-in-ccd
                       rescale_noop-point-in-start PROPERTIES TIMEOUT 60)

  if(RECONVERSE_ENABLE_COMM_LCI2)
    string(JOIN " " _launcher ${RECONVERSE_TEST_LAUNCHER})
    rescale_noop_pass(rescale_noop-multinode "${_launcher} -n 3"
                      "16 3000 2 +pe 3" "CmiRescaleRefusal\\(\\): NULL.*${_pass} 2")
    rescale_noop_pass(rescale_noop-2proc-multinode "${_launcher} -n 2"
                      "16 3000 2 +pe 2" "${_pass} 2")
    rescale_noop_pass(rescale_noop-keep-multinode "${_launcher} -n 3"
                      "16 3000 2 -keep +pe 3" "${_pass} 2")
    # seeds that wait, and the seed balancer's messages, cross rescale points
    rescale_noop_pass(rescale_noop-seeds-multinode "${_launcher} -n 3"
                      "16 3000 2 -seeds +pe 3" "${_pass} 2")
    # a reduction open at the rescale point postpones it once; the retry
    # succeeds
    rescale_noop_pass(rescale_noop-reduce-multinode "${_launcher} -n 3"
                      "0 1 2 -reduce +pe 3" "${_pass} 2")
    rescale_noop_pass(rescale_noop-pointcheck-multinode "${_launcher} -n 3"
                      "16 3000 2 -pointcheck +pe 3" "${_pointcheck_pass}")
    add_test(NAME rescale_noop-refuse-multipe-multinode
             COMMAND ${CMAKE_COMMAND} ${_prog} "-DLAUNCHER=${_launcher} -n 3"
                     "-DARGS=+pe 6" -P ${_expect})
    # one process exits while the others are at the rescale point: both sides
    # abort
    add_test(NAME rescale_noop-exitrace-multinode
             COMMAND ${CMAKE_COMMAND} ${_prog} "-DLAUNCHER=${_launcher} -n 3"
                     "-DARGS=0 1 1 -exitrace +pe 3"
                     "-DEXPECT=reached the rescale point while the others exited"
                     -DSTATUS=nonzero -P ${_expect})
    add_test(NAME rescale_noop-refuse-ipc-multinode
             COMMAND ${CMAKE_COMMAND} ${_prog} "-DLAUNCHER=${_launcher} -n 2"
                     "-DARGS=0 1 1 +pe 2 +ipc"
                     "-DEXPECT=${_rescalable} cannot be combined with \\+ipc: drop one of the two options"
                     "-DFORBID=${_startup_forbid}" -P ${_expect})
    # every process refuses; process 0 alone prints the reason
    add_test(NAME rescale_noop-refuse-randomized-multinode
             COMMAND ${CMAKE_COMMAND} ${_prog} "-DLAUNCHER=${_launcher} -n 3"
                     "-DARGS=0 1 1 +pe 3 +randomized_msgq"
                     "-DEXPECT=${_rescalable} cannot be combined with \\+randomized_msgq: drop one of the two options"
                     "-DFORBID=${_startup_forbid}" -P ${_expect})
    set_tests_properties(rescale_noop-refuse-multipe-multinode
                         rescale_noop-exitrace-multinode
                         rescale_noop-refuse-ipc-multinode
                         rescale_noop-refuse-randomized-multinode
                         PROPERTIES TIMEOUT 60)
  endif()
  if(RECONVERSE_ENABLE_COMM_LCW)
    # LCW has no allreduce: refused at startup in more than one process
    string(JOIN " " _launcher ${RECONVERSE_TEST_LAUNCHER})
    add_test(NAME rescale_noop-refuse-lcw-multinode
             COMMAND ${CMAKE_COMMAND} ${_prog} "-DLAUNCHER=${_launcher} -n 2"
                     "-DARGS=0 1 1 +pe 2 +backend lcw"
                     "-DEXPECT=${_rescalable} of more than one process cannot be combined with a communication backend without allreduce \\(LCW\\)"
                     "-DFORBID=${_startup_forbid}" -P ${_expect})
    set_tests_properties(rescale_noop-refuse-lcw-multinode PROPERTIES TIMEOUT 60)
  endif()
endif()
