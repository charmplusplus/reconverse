# Registrations on one PE while another PE of the process polls the same LCI
# device finish promptly (#346). The second test turns the gate on (it is on
# by default only on macOS) and checks from +lci_send_stats that polls gave way;
# PASS_REGULAR_EXPRESSION makes ctest ignore the exit status, so the time limit
# is checked by FAIL_REGULAR_EXPRESSION.
add_reconverse_executable(rdma_register_while_polling
                          rdma_register_while_polling.cpp)
if(RECONVERSE_ENABLE_COMM_LCI2)
  add_test(NAME rdma_register_while_polling
    COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2
            $<TARGET_FILE:rdma_register_while_polling> +pe 4)
  set_tests_properties(rdma_register_while_polling PROPERTIES TIMEOUT 60
    PASS_REGULAR_EXPRESSION "rdma_register_while_polling: PASS")
  add_test(NAME rdma_register_while_polling-gate
    COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2
            $<TARGET_FILE:rdma_register_while_polling> +pe 4
            +lci_poll_yields_to_mr +lci_send_stats)
  set_tests_properties(rdma_register_while_polling-gate PROPERTIES TIMEOUT 60
    PASS_REGULAR_EXPRESSION
    "process [0-9]+: [1-9][0-9]* polls skipped while memory was registered"
    FAIL_REGULAR_EXPRESSION "took more than")
endif()
