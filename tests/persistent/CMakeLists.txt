add_reconverse_executable(persistent persistent.cpp)

# Two processes with two PEs each: the ring channels cross nodes as well as
# staying within one, so both the one-sided and the intra-node paths run.
add_test(NAME persistent COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2 $<TARGET_FILE:persistent> +pe 4 +expect_inplace)

# Buffers above glibc's mmap threshold (128 KiB), where malloc returns 16 bytes
# past a page: a receive buffer not allocated CMI_ALLOC_ALIGN-aligned is caught.
add_test(NAME persistent_large COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2 $<TARGET_FILE:persistent> +pe 4 +expect_inplace -maxbytes 200000)

# Same, with one-sided transfers disabled, to cover the message-based fallback.
add_test(NAME persistent_nordma COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2 $<TARGET_FILE:persistent> +pe 4 +nordma +expect_inplace)

# A single process: every channel is intra-node, so this covers channel setup,
# teardown, and the intra-node send path rather than the receive buffers.
add_test(NAME persistent_single_node COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 1 $<TARGET_FILE:persistent> +pe 2)
# Same run with the shared-memory IPC pool carrying the traffic between
# the two processes, which is a different delivery path for every send
# above: a pool block rather than an active message.
add_test(NAME persistent-ipc COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2 $<TARGET_FILE:persistent> +pe 4 +ipc +expect_inplace)
# And over an xpmem pool.
if(RECONVERSE_ENABLE_XPMEM)
  add_test(NAME persistent-xpmem COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2
           $<TARGET_FILE:persistent> +pe 4 +ipcmode xpmem)
endif()

# The two-process runs must have had two processes (and run to the end)
set_tests_properties(persistent persistent_large persistent_nordma persistent-ipc
  PROPERTIES PASS_REGULAR_EXPRESSION
  "All persistent communication tests passed on 4 PEs in 2 processes")
