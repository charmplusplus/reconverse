# A counted ring with no-op rescales in the middle (shrink/expand, step R2a).
# One PE per process. The -pump variants make every process run its queued
# messages at the cut, as a process that leaves does.
add_reconverse_executable(rescale_noop rescale_noop.cpp)
if(RECONVERSE_SHRINK_EXPAND)
  add_test(NAME rescale_noop COMMAND rescale_noop 4 2000 3 +pe 1)
  add_test(NAME rescale_noop-pump
           COMMAND rescale_noop 4 2000 3 +pe 1 +rescale_test_pump)
  # A rescalable run refuses several PEs per process at startup.
  add_test(NAME rescale_noop-refuse-multipe COMMAND rescale_noop +pe 2)
  set_tests_properties(rescale_noop rescale_noop-pump PROPERTIES TIMEOUT 120
                       PASS_REGULAR_EXPRESSION "rescale_noop: PASS")
  set_tests_properties(rescale_noop-refuse-multipe PROPERTIES TIMEOUT 60
                       PASS_REGULAR_EXPRESSION "needs one PE per process")
  if(RECONVERSE_ENABLE_COMM_LCI2)
    add_test(NAME rescale_noop-multinode
             COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 3
                     $<TARGET_FILE:rescale_noop> 16 3000 2 +pe 3)
    add_test(NAME rescale_noop-pump-multinode
             COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 3
                     $<TARGET_FILE:rescale_noop> 16 3000 2 +pe 3
                     +rescale_test_pump)
    set_tests_properties(rescale_noop-multinode rescale_noop-pump-multinode
                         PROPERTIES TIMEOUT 120
                         PASS_REGULAR_EXPRESSION "rescale_noop: PASS")
  endif()
endif()
