# Zero-copy transfers between two processes from and into (mock) device
# buffers: an allocation is registered once, again after its memory was freed
# and allocated anew at the same address, by its transfer when no more are
# kept, and per buffer when it is larger than the whole-allocation limit.
add_reconverse_executable(rdma_device_reg_cache rdma_device_reg_cache.cpp)
# The entries of freed buffers go with the next misses: with few entries, one.
add_reconverse_executable(rdma_device_reg_cache_freed
                          rdma_device_reg_cache_freed.cpp)
# Many entries, in a device table that places its allocations: round-robin
# checks, overlapping allocations, overlapping buffer entries in an allocation
# over the whole-allocation limit, least-recently-used eviction.
add_reconverse_executable(rdma_device_reg_cache_many
                          rdma_device_reg_cache_many.cpp)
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
  # The allocation of steps 22-29 (2 MiB) over a 1 MiB limit: an entry per
  # buffer, which a repeat of the buffer hits.
  add_test(NAME rdma_device_reg_cache-whole-max-1
    COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2 $<TARGET_FILE:rdma_device_reg_cache>
            1024 1 +pe 2 +nocopy_device_reg_cache 1024
            +nocopy_device_reg_whole_max_mb 1)
  set_tests_properties(rdma_device_reg_cache-whole-max-1 PROPERTIES TIMEOUT 60
    PASS_REGULAR_EXPRESSION "allocation per buffer, [0-9]+ made in process 0 PASS")
  foreach(kept 1024 3)
    add_test(NAME rdma_device_reg_cache_many-${kept}
      COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2
              $<TARGET_FILE:rdma_device_reg_cache_many> ${kept} +pe 2
              +nocopy_device_reg_cache ${kept}
              +nocopy_device_reg_whole_max_mb 1)
    set_tests_properties(rdma_device_reg_cache_many-${kept} PROPERTIES
      TIMEOUT 60 PASS_REGULAR_EXPRESSION "kept ${kept} PASS")
  endforeach()
endif()
