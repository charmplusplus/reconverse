add_reconverse_executable(ipc_test ipc_test.cpp)
# One process: nothing to share memory with, so +ipc declines and every
# message still has to arrive.
add_test(NAME ipc-onenode COMMAND ipc_test +pe 2 +ipc)
# The same with more ranks than cores, each of which must pass the startup
# barriers; before the fix, 9 of 10 such runs hung on an 8-core machine.
add_test(NAME ipc-onenode-pe16 COMMAND ipc_test +pe 16 +ipc)
set_tests_properties(ipc-onenode-pe16 PROPERTIES TIMEOUT 60
  PASS_REGULAR_EXPRESSION
  "ipc ignored: this job has a single process.*0 deliveries acknowledged"
  FAIL_REGULAR_EXPRESSION "Called CmiAbort;Stack trace;Segmentation")
# The cases that matter: the same traffic with the pool on and with it off.
add_test(NAME ipc-off COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2
         $<TARGET_FILE:ipc_test> +pe 4)
add_test(NAME ipc-shm COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2
         $<TARGET_FILE:ipc_test> +pe 4 +ipc +ipcmode shm)
# auto is POSIX shared memory even where xpmem is built in and available.
add_test(NAME ipc-auto COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 3
         $<TARGET_FILE:ipc_test> +pe 3 +ipc +expect-impl posixshm)
# A pool small enough that the allocator has to recycle blocks, and a cutoff
# well under the largest message, so both paths get exercised in one run.
add_test(NAME ipc-smallpool COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2
         $<TARGET_FILE:ipc_test> +pe 4 +ipc ++ipcpoolsize 262144)
# Same traffic under the original scheduler loop: the pool is drained from
# both scheduler implementations, and this is the one that covers the other.
add_test(NAME ipc-shm-old-scheduler COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2
         $<TARGET_FILE:ipc_test> +pe 4 +ipc +ipcmode shm +old-scheduler)

# xpmem is never chosen by auto, so it runs only where a build asks for it by
# name, and these entries need /dev/xpmem on the host the tests run on.
if(RECONVERSE_ENABLE_XPMEM)
  add_test(NAME ipc-xpmem COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2
           $<TARGET_FILE:ipc_test> +pe 4 +ipcmode xpmem +expect-impl xpmem)
  add_test(NAME ipc-xpmem-3proc COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 3
           $<TARGET_FILE:ipc_test> +pe 3 +ipcmode xpmem +expect-impl xpmem)
  add_test(NAME ipc-xpmem-smallpool COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2
           $<TARGET_FILE:ipc_test> +pe 4 +ipcmode xpmem ++ipcpoolsize 262144
           +expect-impl xpmem)
endif()
