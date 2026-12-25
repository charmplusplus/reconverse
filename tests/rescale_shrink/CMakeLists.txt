# Rescales that remove processes (rescale_shrink.cpp), one PE per process.
if(RECONVERSE_SHRINK_EXPAND AND NOT CMK_USE_SHMEM AND RECONVERSE_ENABLE_COMM_LCI2)
  add_reconverse_executable(rescale_shrink rescale_shrink.cpp)
  string(JOIN " " _launcher ${RECONVERSE_TEST_LAUNCHER})
  # LCI over libfabric; its ibv backend cannot change the set of processes.
  function(rescale_shrink_test name procs steps)
    add_test(NAME ${name}
             COMMAND ${CMAKE_COMMAND} -DPROG=$<TARGET_FILE:rescale_shrink>
                     "-DLAUNCHER=${_launcher} -n ${procs}"
                     "-DARGS=${steps} +pe ${procs}"
                     "-DEXPECT=left after rescale 1.*rescale_shrink: PASS|rescale_shrink: PASS.*left after rescale 1"
                     -DSTATUS=0
                     -P ${CMAKE_CURRENT_SOURCE_DIR}/../rescale_noop/expect_refusal.cmake)
    set_tests_properties(${name} PROPERTIES TIMEOUT 60
                         ENVIRONMENT "LCI_ATTR_BACKEND=ofi")
  endfunction()
  rescale_shrink_test(rescale_shrink-last-multinode 4 "3")
  rescale_shrink_test(rescale_shrink-interior-multinode 4 "1")
  rescale_shrink_test(rescale_shrink-two-multinode 4 "1,3")
  rescale_shrink_test(rescale_shrink-repeat-multinode 4 "2 1 1")
endif()
