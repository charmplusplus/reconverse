add_reconverse_executable(ipc_order ipc_order.cpp)
# Two processes on one host, one PE each: one burst from PE 0 to PE 1, which
# must arrive in the order sent (see the note in ipc_order.cpp).
add_test(NAME ipc_order COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2
         $<TARGET_FILE:ipc_order> +pe 2 +ipc +expect-ipc)
# Four PEs per process: each has its own receive queue, and four bursts,
# rank r to rank r, cross the pool at once; each must still arrive in order.
add_test(NAME ipc_order-multi COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2
         $<TARGET_FILE:ipc_order> +pe 8 +ipc +expect-ipc)
# The same burst over the backend. The backend promises no ordering either,
# so this one only has to deliver every message intact.
add_test(NAME ipc_order-noipc COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2
         $<TARGET_FILE:ipc_order> +pe 2)
# The original scheduler loop drains the pool through a different path.
add_test(NAME ipc_order-old-scheduler COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2
         $<TARGET_FILE:ipc_order> +pe 2 +ipc +expect-ipc +old-scheduler)
# The multi-PE burst over the xpmem pool (never chosen by +ipc alone).
if(RECONVERSE_ENABLE_XPMEM)
  add_test(NAME ipc_order-xpmem COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2
           $<TARGET_FILE:ipc_order> +pe 8 +ipcmode xpmem +expect-ipc)
endif()

# A +expect-ipc run skips when the two processes are not on one host.
get_property(_ipc_order_tests DIRECTORY PROPERTY TESTS)
set_tests_properties(${_ipc_order_tests} PROPERTIES
  SKIP_REGULAR_EXPRESSION "ipc_order SKIP")

# The skip itself: +skip_cpu_topology makes each process a host of its own.
# Registered after the property above, so that it passes on the SKIP line.
add_test(NAME ipc_order-otherhost COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2
         $<TARGET_FILE:ipc_order> +pe 2 +ipc +expect-ipc +skip_cpu_topology)
set_tests_properties(ipc_order-otherhost PROPERTIES TIMEOUT 60
  PASS_REGULAR_EXPRESSION "ipc_order SKIP"
  FAIL_REGULAR_EXPRESSION "PASS|passed|ipc_order: [0-9]+ messages")
