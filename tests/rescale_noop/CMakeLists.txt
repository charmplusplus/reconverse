# No-op rescales during a counted ring, one PE per process. rescale_noop.cpp
# lists the checks and the modes.
add_reconverse_executable(rescale_noop rescale_noop.cpp)
if(RECONVERSE_SHRINK_EXPAND)
  set(_expect ${CMAKE_CURRENT_SOURCE_DIR}/expect_refusal.cmake)
  set(_prog -DPROG=$<TARGET_FILE:rescale_noop>)

  add_test(NAME rescale_noop COMMAND rescale_noop 4 2000 3 +pe 1)
  add_test(NAME rescale_noop-reduce COMMAND rescale_noop 4 2000 2 -reduce +pe 1)
  set_tests_properties(rescale_noop rescale_noop-reduce PROPERTIES TIMEOUT 120
                       PASS_REGULAR_EXPRESSION "rescale_noop: PASS")
  # the layer above's check postpones each rescale twice; PE 0 names the entry
  set(_cutcheck_pass "postponed: test-open: 1 open.*rescale_noop: PASS")
  add_test(NAME rescale_noop-cutcheck
           COMMAND rescale_noop 4 2000 2 -cutcheck +pe 1)
  set_tests_properties(rescale_noop-cutcheck PROPERTIES TIMEOUT 120
                       PASS_REGULAR_EXPRESSION "${_cutcheck_pass}")

  # Runs that must stop with a given message: exit status 1, or an abort
  # without a segmentation fault.
  add_test(NAME rescale_noop-refuse-multipe
           COMMAND ${CMAKE_COMMAND} ${_prog} "-DARGS=+pe 2" -P ${_expect})
  add_test(NAME rescale_noop-refuse-randomized
           COMMAND ${CMAKE_COMMAND} ${_prog}
                   "-DARGS=0 1 1 +pe 1 +randomized_msgq"
                   "-DEXPECT=cannot rescale: \\+randomized_msgq"
                   -DSTATUS=nonzero -P ${_expect})
  add_test(NAME rescale_noop-wrongreg
           COMMAND ${CMAKE_COMMAND} ${_prog} "-DARGS=0 1 1 -wrongreg +pe 1"
                   "-DEXPECT=is of a different function" -DSTATUS=nonzero
                   -P ${_expect})
  add_test(NAME rescale_noop-skipreg
           COMMAND ${CMAKE_COMMAND} ${_prog} "-DARGS=0 1 1 -skipreg +pe 1"
                   "-DEXPECT=registered [0-9]+ handlers by the end of its start"
                   -DSTATUS=nonzero -P ${_expect})
  add_test(NAME rescale_noop-exit-while-pending
           COMMAND ${CMAKE_COMMAND} ${_prog}
                   "-DARGS=0 1 1 -exitwhilepending +pe 1"
                   "-DEXPECT=arrived while a rescale is pending"
                   -DSTATUS=nonzero -P ${_expect})
  add_test(NAME rescale_noop-arm-in-thread
           COMMAND ${CMAKE_COMMAND} ${_prog} "-DARGS=0 1 1 -armInThread +pe 1"
                   "-DEXPECT=must be taken on the PE's main thread"
                   -DSTATUS=nonzero -P ${_expect})
  set_tests_properties(rescale_noop-refuse-multipe
                       rescale_noop-refuse-randomized rescale_noop-wrongreg
                       rescale_noop-skipreg rescale_noop-exit-while-pending
                       rescale_noop-arm-in-thread PROPERTIES TIMEOUT 60)

  if(RECONVERSE_ENABLE_COMM_LCI2)
    string(JOIN " " _launcher ${RECONVERSE_TEST_LAUNCHER})
    add_test(NAME rescale_noop-multinode
             COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 3
                     $<TARGET_FILE:rescale_noop> 16 3000 2 +pe 3)
    add_test(NAME rescale_noop-2proc-multinode
             COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2
                     $<TARGET_FILE:rescale_noop> 16 3000 2 +pe 2)
    # a reduction open at the cut postpones it once; the retry succeeds
    add_test(NAME rescale_noop-reduce-multinode
             COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 3
                     $<TARGET_FILE:rescale_noop> 0 1 2 -reduce +pe 3)
    set_tests_properties(rescale_noop-multinode rescale_noop-2proc-multinode
                         rescale_noop-reduce-multinode
                         PROPERTIES TIMEOUT 120
                         PASS_REGULAR_EXPRESSION "rescale_noop: PASS")
    add_test(NAME rescale_noop-cutcheck-multinode
             COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 3
                     $<TARGET_FILE:rescale_noop> 16 3000 2 -cutcheck +pe 3)
    set_tests_properties(rescale_noop-cutcheck-multinode PROPERTIES TIMEOUT 120
                         PASS_REGULAR_EXPRESSION "${_cutcheck_pass}")
    add_test(NAME rescale_noop-refuse-multipe-multinode
             COMMAND ${CMAKE_COMMAND} ${_prog} "-DLAUNCHER=${_launcher} -n 3"
                     "-DARGS=+pe 6" -P ${_expect})
    # one process exits while the others take the cut: both sides abort
    add_test(NAME rescale_noop-exitrace-multinode
             COMMAND ${CMAKE_COMMAND} ${_prog} "-DLAUNCHER=${_launcher} -n 3"
                     "-DARGS=0 1 1 -exitrace +pe 3"
                     "-DEXPECT=took the rescale cut while the others exited"
                     -DSTATUS=nonzero -P ${_expect})
    # +ipc has no effect in one process, so this test uses two
    add_test(NAME rescale_noop-refuse-ipc-multinode
             COMMAND ${CMAKE_COMMAND} ${_prog} "-DLAUNCHER=${_launcher} -n 2"
                     "-DARGS=0 1 1 +pe 2 +ipc"
                     "-DEXPECT=cannot rescale: \\+ipc" -DSTATUS=nonzero
                     -P ${_expect})
    set_tests_properties(rescale_noop-refuse-multipe-multinode
                         rescale_noop-exitrace-multinode
                         rescale_noop-refuse-ipc-multinode PROPERTIES TIMEOUT 60)
  endif()
endif()
