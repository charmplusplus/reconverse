add_reconverse_executable(ipc_poolfull ipc_poolfull.cpp)
# A 64 KiB segment and a burst of 400 1 KiB messages that the receiver holds
# until all have arrived: the segment fills, the rest go over the network,
# and the freed blocks come back to their sender for the second burst.
add_test(NAME ipc_poolfull COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2
         $<TARGET_FILE:ipc_poolfull> +pe 2 +ipc ++ipcpoolsize 65536)
add_test(NAME ipc_poolfull-multi COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2
         $<TARGET_FILE:ipc_poolfull> +pe 4 +ipc ++ipcpoolsize 65536)
# The same fill-and-recycle with an xpmem segment.
if(RECONVERSE_ENABLE_XPMEM)
  add_test(NAME ipc_poolfull-xpmem COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2
           $<TARGET_FILE:ipc_poolfull> +pe 4 +ipcmode xpmem ++ipcpoolsize 65536)
endif()

# A run whose two processes are not on one host skips. Any other run passes
# only on the line printed after both bursts, followed by process 0's line at
# exit on the pool's teardown, so a run without the pool fails.
get_property(_ipc_poolfull_tests DIRECTORY PROPERTY TESTS)
set_tests_properties(${_ipc_poolfull_tests} PROPERTIES
  SKIP_REGULAR_EXPRESSION "ipc_poolfull SKIP"
  PASS_REGULAR_EXPRESSION "ipc_poolfull: passed.*ipc_poolfull: at exit, the segment is mapped")

# The skip itself: +skip_cpu_topology makes each process a host of its own.
# Registered after the property above, so that it passes on the SKIP line.
add_test(NAME ipc_poolfull-otherhost COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2
         $<TARGET_FILE:ipc_poolfull> +pe 2 +ipc ++ipcpoolsize 65536
         +skip_cpu_topology)
set_tests_properties(ipc_poolfull-otherhost PROPERTIES TIMEOUT 60
  PASS_REGULAR_EXPRESSION "ipc_poolfull SKIP"
  FAIL_REGULAR_EXPRESSION "PASS|passed")
