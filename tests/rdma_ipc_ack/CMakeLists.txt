add_reconverse_executable(rdma_ipc_ack ack_order.cpp)

# The case the test exists for: two processes on one host with the pool
# carrying their messages, so a destination ack the runtime did not hold back
# would overtake the put it acknowledges.
add_test(NAME rdma_ipc_ack COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2
         $<TARGET_FILE:rdma_ipc_ack> +pe 2 +ipc +expect-ipc)

# The same traffic with the pool off, which is what the ordering scope falls
# back to. A failure here is a broken put, not a broken ack.
add_test(NAME rdma_ipc_ack-noipc COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2
         $<TARGET_FILE:rdma_ipc_ack> +pe 2)

# No one-sided put at all: the ack comes from the destination, after the data,
# and may travel through the pool. Covers the copy-based fallback's ordering.
add_test(NAME rdma_ipc_ack-nordma COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2
         $<TARGET_FILE:rdma_ipc_ack> +pe 2 +ipc +expect-ipc +nordma)

# The put/ack ordering with the xpmem pool as the second channel.
if(RECONVERSE_ENABLE_XPMEM)
  add_test(NAME rdma_ipc_ack-xpmem COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2
           $<TARGET_FILE:rdma_ipc_ack> +pe 2 +ipcmode xpmem +expect-ipc)
endif()

# A +expect-ipc run skips when the two processes are not on one host.
get_property(_rdma_ipc_ack_tests DIRECTORY PROPERTY TESTS)
set_tests_properties(${_rdma_ipc_ack_tests} PROPERTIES
  SKIP_REGULAR_EXPRESSION "rdma_ipc_ack SKIP")

# The skip itself: +skip_cpu_topology makes each process a host of its own.
# Registered after the property above, so that it passes on the SKIP line.
add_test(NAME rdma_ipc_ack-otherhost COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2
         $<TARGET_FILE:rdma_ipc_ack> +pe 2 +ipc +expect-ipc +skip_cpu_topology)
set_tests_properties(rdma_ipc_ack-otherhost PROPERTIES TIMEOUT 60
  PASS_REGULAR_EXPRESSION "rdma_ipc_ack SKIP"
  FAIL_REGULAR_EXPRESSION "PASS|passed|rdmaPut ack ordering:")
