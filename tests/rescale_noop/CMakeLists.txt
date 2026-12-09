# A counted ring with no-op rescales in the middle (shrink/expand, step R2a).
# One PE per process.
add_reconverse_executable(rescale_noop rescale_noop.cpp)
if(RECONVERSE_SHRINK_EXPAND)
  add_test(NAME rescale_noop COMMAND rescale_noop 4 2000 3 +pe 1)
  set_tests_properties(rescale_noop PROPERTIES TIMEOUT 120
                       PASS_REGULAR_EXPRESSION "rescale_noop: PASS")
  # A rescalable run refuses several PEs per process at startup, with exit
  # status 1 on every process and no crash (expect_refusal.cmake).
  add_test(NAME rescale_noop-refuse-multipe
           COMMAND ${CMAKE_COMMAND} -DPROG=$<TARGET_FILE:rescale_noop>
                   "-DARGS=+pe 2"
                   -P ${CMAKE_CURRENT_SOURCE_DIR}/expect_refusal.cmake)
  set_tests_properties(rescale_noop-refuse-multipe PROPERTIES TIMEOUT 60)
  if(RECONVERSE_ENABLE_COMM_LCI2)
    add_test(NAME rescale_noop-multinode
             COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 3
                     $<TARGET_FILE:rescale_noop> 16 3000 2 +pe 3)
    string(JOIN " " _rescale_launcher ${RECONVERSE_TEST_LAUNCHER})
    add_test(NAME rescale_noop-refuse-multipe-multinode
             COMMAND ${CMAKE_COMMAND} -DPROG=$<TARGET_FILE:rescale_noop>
                     "-DLAUNCHER=${_rescale_launcher} -n 3" "-DARGS=+pe 6"
                     -P ${CMAKE_CURRENT_SOURCE_DIR}/expect_refusal.cmake)
    set_tests_properties(rescale_noop-refuse-multipe-multinode
                         PROPERTIES TIMEOUT 60)
    set_tests_properties(rescale_noop-multinode
                         PROPERTIES TIMEOUT 120
                         PASS_REGULAR_EXPRESSION "rescale_noop: PASS")
  endif()
endif()
