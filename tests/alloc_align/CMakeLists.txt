# Every CmiAlloc block is 64-byte aligned: the fallback allocator (one
# process), the LCI message pool and the out-of-pool allocation (two
# processes), with blocks freed by a PE of another pool.
add_reconverse_executable(alloc_align alloc_align.cpp)
add_test(NAME alloc_align-onepe COMMAND alloc_align +pe 1)
add_test(NAME alloc_align COMMAND alloc_align +pe 2)
add_test(NAME alloc_align-multinode
  COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2 $<TARGET_FILE:alloc_align> +pe 4)
add_test(NAME alloc_align-multinode-noremotefree
  COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2 $<TARGET_FILE:alloc_align> +pe 4
          +nomempool_remote_free)
set_tests_properties(alloc_align-onepe alloc_align alloc_align-multinode
                     alloc_align-multinode-noremotefree PROPERTIES
  TIMEOUT 120 PASS_REGULAR_EXPRESSION "every block 64-byte aligned PASS")
# The two-process runs must have had two processes, so the LCI pool was used
set_tests_properties(alloc_align-multinode alloc_align-multinode-noremotefree
  PROPERTIES PASS_REGULAR_EXPRESSION
  "4 PEs in 2 processes, .* every block 64-byte aligned PASS")
