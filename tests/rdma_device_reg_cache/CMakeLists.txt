# Zero-copy gets between two processes from and into (mock) device buffers:
# a buffer is registered once, again after its memory was freed and allocated
# anew at the same address, and by its transfer when no more are kept.
add_reconverse_executable(rdma_device_reg_cache rdma_device_reg_cache.cpp)
# The entries of freed buffers go with the next misses: with few entries, one.
add_reconverse_executable(rdma_device_reg_cache_freed
                          rdma_device_reg_cache_freed.cpp)
if(RECONVERSE_ENABLE_COMM_LCI2)
  foreach(kept 1024 1 0)
    add_test(NAME rdma_device_reg_cache-${kept}
      COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2 $<TARGET_FILE:rdma_device_reg_cache>
              ${kept} +pe 2 +nocopy_device_reg_cache ${kept})
    set_tests_properties(rdma_device_reg_cache-${kept} PROPERTIES TIMEOUT 60
      PASS_REGULAR_EXPRESSION "made in process 0 PASS")
  endforeach()
  add_test(NAME rdma_device_reg_cache_freed
    COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2
            $<TARGET_FILE:rdma_device_reg_cache_freed> +pe 2)
  set_tests_properties(rdma_device_reg_cache_freed PROPERTIES TIMEOUT 60
    PASS_REGULAR_EXPRESSION "buffers PASS")
endif()
