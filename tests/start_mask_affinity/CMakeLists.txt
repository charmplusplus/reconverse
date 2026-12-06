# +setcpuaffinity keeps each process's PEs within the CPUs it was started on
# (reconverse#347), unless they are on too few cores for its PEs.
# --cores N narrows the process's mask to the last hardware thread of each of
# the host's last N cores before ConverseInit, as taskset would;
# --whole-cores N to every hardware thread of those cores; --mixed-cores N to
# every hardware thread of all but the last of them and one thread of that
# one. A run is skipped (77) on a host with too few cores for that to narrow
# anything. Binding is only implemented, and so only checked, on Linux with
# hwloc.
add_reconverse_executable(start_mask_affinity start_mask_affinity.cpp)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND RECONVERSE_ENABLE_CPU_AFFINITY)
  # One process on 2 cores, one PE on each.
  add_test(NAME start_mask_affinity
           COMMAND start_mask_affinity --cores 2 +pe 2 +setcpuaffinity
                   +showcpuaffinity)
  # A process the launcher did not narrow: placement over the whole host.
  add_test(NAME start_mask_affinity_unbound
           COMMAND start_mask_affinity +pe 2 +setcpuaffinity)
  # 2 PEs and one core (two CPUs on a host with 2 hardware threads per core):
  # the mask is too small, so the PEs are placed as if the process were not
  # bound, on two cores, not stacked on that one.
  add_test(NAME start_mask_affinity_narrow
           COMMAND start_mask_affinity --whole-cores 1 +pe 2 +setcpuaffinity
                   +showcpuaffinity)
  # 2 PEs and 2 cores, all the hardware threads of one of them in the mask
  # (CPUs 0, 1 and 3 on a host of 2 cores x 2 threads): the PEs stay inside,
  # a core each. Taking the mask's CPUs in order would put both on core 0.
  add_test(NAME start_mask_affinity_mixed
           COMMAND start_mask_affinity --mixed-cores 2 +pe 2 +setcpuaffinity
                   +showcpuaffinity)
  # Two processes started on the same 2 cores, one PE each: they must divide
  # the cores, which needs the topology gather to group them.
  add_test(NAME start_mask_affinity-multinode
           COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2
                   $<TARGET_FILE:start_mask_affinity> --cores 2 +pe 2
                   +setcpuaffinity)
  # The same without the gather: each process sees only itself, both PEs go
  # to one core, and the check must say so. Passing on that message, not on
  # the exit status, keeps an unrelated failure from passing.
  add_test(NAME start_mask_affinity-multinode-nogather
           COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2
                   $<TARGET_FILE:start_mask_affinity> --cores 2 +pe 2
                   +setcpuaffinity +skip_cpu_topology)
  set_tests_properties(start_mask_affinity-multinode-nogather PROPERTIES
                       PASS_REGULAR_EXPRESSION
                       "2 PEs on 2 cores allow at most 1 per core")
  # Two processes started on the same 2 cores, two PEs each: each process
  # fits alone, but the group does not, so all four PEs are placed as if
  # the processes were not bound. Deciding per process would put all four
  # inside the mask, which the check counts whatever masks the launcher gave.
  add_test(NAME start_mask_affinity-multinode-fallback
           COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2
                   $<TARGET_FILE:start_mask_affinity> --cores 2 +pe 4
                   +setcpuaffinity)
  set_tests_properties(start_mask_affinity start_mask_affinity_unbound
                       start_mask_affinity_narrow start_mask_affinity_mixed
                       start_mask_affinity-multinode
                       start_mask_affinity-multinode-nogather
                       start_mask_affinity-multinode-fallback
                       PROPERTIES TIMEOUT 60 SKIP_RETURN_CODE 77)
endif()
