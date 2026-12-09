add_reconverse_executable(args_test args_test.cpp)
add_test(NAME args COMMAND args_test +pe 2 -int 42 -intglued=7 -long 5000000000
  -dbl 2.5 -str hello -flag -size 3M -old 9)

# A bad +pe in a run of several processes is refused with exit status 1 on
# every process and no crash (also in a build without
# RECONVERSE_SHRINK_EXPAND).
if(RECONVERSE_ENABLE_COMM_LCI2)
  string(JOIN " " _args_launcher ${RECONVERSE_TEST_LAUNCHER})
  add_test(NAME args-refuse-pe-multinode
           COMMAND ${CMAKE_COMMAND} -DPROG=$<TARGET_FILE:args_test>
                   "-DLAUNCHER=${_args_launcher} -n 3" "-DARGS=+pe 4"
                   "-DEXPECT=Number of PEs must be a multiple of number of nodes"
                   -P ${PROJECT_SOURCE_DIR}/tests/rescale_noop/expect_refusal.cmake)
  set_tests_properties(args-refuse-pe-multinode PROPERTIES TIMEOUT 60)
endif()
