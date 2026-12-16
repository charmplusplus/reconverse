# Zero-byte zero-copy gets and puts between two processes complete without a
# network put, each with one acknowledgement, and write nothing.
add_reconverse_executable(rdma_zero_bytes rdma_zero_bytes.cpp)
add_test(NAME rdma_zero_bytes
  COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2 $<TARGET_FILE:rdma_zero_bytes> +pe 4)
add_test(NAME rdma_zero_bytes-nordma
  COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2 $<TARGET_FILE:rdma_zero_bytes> +pe 2
          +nordma)
set_tests_properties(rdma_zero_bytes rdma_zero_bytes-nordma PROPERTIES
  TIMEOUT 60 PASS_REGULAR_EXPRESSION "nothing written PASS")
