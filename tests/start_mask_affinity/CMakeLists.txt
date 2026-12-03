# +setcpuaffinity keeps each process's PEs within the CPUs the process was
# started on (reconverse#347). --last-cpus N narrows the process's mask to its
# last N CPUs before ConverseInit, as taskset would; the run is skipped (77)
# on a machine with too few CPUs for that to narrow anything. Binding is only
# implemented, and so only checked, on Linux with hwloc.
add_reconverse_executable(start_mask_affinity start_mask_affinity.cpp)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND RECONVERSE_ENABLE_CPU_AFFINITY)
  # One process on its last 2 CPUs.
  add_test(NAME start_mask_affinity
           COMMAND start_mask_affinity --last-cpus 2 +pe 2 +setcpuaffinity
                   +showcpuaffinity)
  # A process the launcher did not narrow: placement over the whole host.
  add_test(NAME start_mask_affinity_unbound
           COMMAND start_mask_affinity +pe 2 +setcpuaffinity)
  # Two processes started on the same 4 CPUs must divide them.
  add_test(NAME start_mask_affinity-multinode
           COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2
                   $<TARGET_FILE:start_mask_affinity> --last-cpus 4 +pe 4
                   +setcpuaffinity)
  set_tests_properties(start_mask_affinity start_mask_affinity_unbound
                       start_mask_affinity-multinode
                       PROPERTIES TIMEOUT 60 SKIP_RETURN_CODE 77)
endif()
