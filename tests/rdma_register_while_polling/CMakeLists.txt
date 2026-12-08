# Registrations on one PE while another PE of the process polls the same LCI
# device finish promptly (#346).
add_reconverse_executable(rdma_register_while_polling
                          rdma_register_while_polling.cpp)
if(RECONVERSE_ENABLE_COMM_LCI2)
  add_test(NAME rdma_register_while_polling
    COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2
            $<TARGET_FILE:rdma_register_while_polling> +pe 4)
  set_tests_properties(rdma_register_while_polling PROPERTIES TIMEOUT 60
    PASS_REGULAR_EXPRESSION "rdma_register_while_polling: PASS")
endif()
