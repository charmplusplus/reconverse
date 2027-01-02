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

# A run passes only on the line printed after both bursts, followed by
# process 0's line at exit on the pool's teardown, so a run without the pool
# fails; one whose two processes are not on one host aborts (label samehost).
get_property(_ipc_poolfull_tests DIRECTORY PROPERTY TESTS)
set_tests_properties(${_ipc_poolfull_tests} PROPERTIES LABELS samehost
  PASS_REGULAR_EXPRESSION "ipc_poolfull: passed.*ipc_poolfull: at exit, the segment is mapped")
