add_reconverse_executable(rdma_ping ping.cpp)
add_test(NAME rdma_ping COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2 $<TARGET_FILE:rdma_ping> +pe 2)
# The puts of 1, 7 and 63 bytes fit LCI's inject size. None may complete in
# the post call: the ack sent from the completion must follow the data
# (doc/internals/comm-backend.md, "Completion of a put"). Process 0 makes the
# puts; PASS_REGULAR_EXPRESSION makes ctest ignore the exit status, so a wrong
# byte is caught by FAIL_REGULAR_EXPRESSION.
if(RECONVERSE_ENABLE_COMM_LCI2)
  add_test(NAME rdma_ping-put-delivery
    COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2 $<TARGET_FILE:rdma_ping> +pe 2
            +lci_send_stats)
  set_tests_properties(rdma_ping-put-delivery PROPERTIES TIMEOUT 60
    PASS_REGULAR_EXPRESSION
    "process 0: [1-9][0-9]* puts, 0 of them completed in the post call"
    FAIL_REGULAR_EXPRESSION "byte [0-9]+ is|guard byte|acknowledgement")
endif()
