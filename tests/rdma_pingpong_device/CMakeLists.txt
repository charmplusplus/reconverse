if(RECONVERSE_ENABLE_CUDA OR RECONVERSE_ENABLE_HIP)
  add_reconverse_executable(rdma_pingpong_device pingpong_device.cpp)
  # -check: every get's bytes, which differ per round, so a registration of
  # an earlier round's freed buffer gives wrong bytes on a GPU network.
  add_test(NAME rdma_pingpong_device
           COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2
                   $<TARGET_FILE:rdma_pingpong_device> +pe 2 -check)
  # The same with one registration of a device buffer kept per process.
  add_test(NAME rdma_pingpong_device_regcache1
           COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2
                   $<TARGET_FILE:rdma_pingpong_device> +pe 2 -check
                   +nocopy_device_reg_cache 1)
  # The copy-based path between processes, with every get's data checked:
  # the owner copies its device buffer into a message (CmiIssueRputCopyBased)
  # and the reader copies the message into its device buffer (putDataHandler).
  add_test(NAME rdma_pingpong_device_nordma
           COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2
                   $<TARGET_FILE:rdma_pingpong_device> +pe 2 +nordma -check)
endif()
