# +setcpuaffinity keeps each process's PEs within the CPUs the process was
# started on (reconverse#347), unless they are too few for its PEs.
# --last-cpus N narrows the process's mask to its last N CPUs before
# ConverseInit, as taskset would; the run is skipped (77) on a machine with too
# few CPUs for that to narrow anything. Binding is only implemented, and so
# only checked, on Linux with hwloc.
add_reconverse_executable(start_mask_affinity start_mask_affinity.cpp)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND RECONVERSE_ENABLE_CPU_AFFINITY)
  # One process on its last 2 CPUs, one PE on each.
  add_test(NAME start_mask_affinity
           COMMAND start_mask_affinity --last-cpus 2 +pe 2 +setcpuaffinity
                   +showcpuaffinity)
  # A process the launcher did not narrow: placement over the whole host.
  add_test(NAME start_mask_affinity_unbound
           COMMAND start_mask_affinity +pe 2 +setcpuaffinity)
  # 4 PEs and 1 CPU: the mask is too small, so the PEs are placed as if the
  # process were not bound, not stacked on that CPU.
  add_test(NAME start_mask_affinity_narrow
           COMMAND start_mask_affinity --last-cpus 1 +pe 4 +setcpuaffinity
                   +showcpuaffinity)
  # Two processes started on the same 2 CPUs, one PE each: they must divide
  # the CPUs, which needs the topology gather to group them.
  add_test(NAME start_mask_affinity-multinode
           COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2
                   $<TARGET_FILE:start_mask_affinity> --last-cpus 2 +pe 2
                   +setcpuaffinity)
  # The same without the gather: each process sees only itself, both PEs go
  # to one CPU, and the check must say so. Passing on that message, not on
  # the exit status, keeps an unrelated failure from passing.
  add_test(NAME start_mask_affinity-multinode-nogather
           COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2
                   $<TARGET_FILE:start_mask_affinity> --last-cpus 2 +pe 2
                   +setcpuaffinity +skip_cpu_topology)
  set_tests_properties(start_mask_affinity-multinode-nogather PROPERTIES
                       PASS_REGULAR_EXPRESSION
                       "2 PEs on 2 CPUs allow at most 1 per CPU")
  set_tests_properties(start_mask_affinity start_mask_affinity_unbound
                       start_mask_affinity_narrow start_mask_affinity-multinode
                       start_mask_affinity-multinode-nogather
                       PROPERTIES TIMEOUT 60 SKIP_RETURN_CODE 77)
endif()
