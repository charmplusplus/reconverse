add_reconverse_executable(cld_test cld_test.cpp)
add_test(NAME cld COMMAND cld_test +pe 4)
add_test(NAME cld-onepe COMMAND cld_test +pe 1)
add_test(NAME cld-multinode COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2 $<TARGET_FILE:cld_test> +pe 4)

add_reconverse_executable(seed_tree seed_tree.cpp)
add_test(NAME seed_tree COMMAND seed_tree +pe 4)
add_test(NAME seed_tree-onepe COMMAND seed_tree +pe 1)
add_test(NAME seed_tree-old COMMAND seed_tree +pe 4 +old-scheduler)
add_test(NAME seed_tree-randomized COMMAND seed_tree +pe 4 +randomized_msgq)
add_test(NAME seed_tree-multinode COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2 $<TARGET_FILE:seed_tree> +pe 4)

add_reconverse_executable(seed_waves seed_waves.cpp)
add_test(NAME seed_waves-pe2 COMMAND seed_waves 0 20 +pe 2)
add_test(NAME seed_waves COMMAND seed_waves 0 20 +pe 4)
# load reports that run in another order than they were sent
add_test(NAME seed_waves-randomized COMMAND seed_waves 0 200 +pe 4 +randomized_msgq)
# many seeds in one batch, some of them large
add_test(NAME seed_waves-flat COMMAND seed_waves 400 5 3000 +pe 4)
add_test(NAME seed_waves-flat-multinode COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2 $<TARGET_FILE:seed_waves> 400 5 3000 +pe 4)

add_reconverse_executable(seed_priority seed_priority.cpp)
target_include_directories(seed_priority PRIVATE ${PROJECT_SOURCE_DIR}/src)
add_test(NAME seed_priority-onepe COMMAND seed_priority +pe 1)
add_test(NAME seed_priority-onepe-old COMMAND seed_priority +pe 1 +old-scheduler)
add_test(NAME seed_priority COMMAND seed_priority +pe 4)
add_test(NAME seed_priority-multinode COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2 $<TARGET_FILE:seed_priority> +pe 4)

add_executable(seed_graph seed_graph.cpp)
target_compile_features(seed_graph PRIVATE cxx_std_17)
target_include_directories(seed_graph PRIVATE ${PROJECT_SOURCE_DIR}/src)
add_test(NAME seed_graph COMMAND seed_graph)

if(RECONVERSE_SEED_LB STREQUAL "neighborhood")
  # more PEs than neighbors + 1, so that not every PE is a neighbor
  add_test(NAME seed_tree-graph COMMAND seed_tree +pe 8)
  add_test(NAME seed_waves-graph COMMAND seed_waves 400 5 +pe 8 +cldC 4)
  # neighbors in the own process and in others, and without the preference
  add_test(NAME seed_tree-graph-multinode COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2 $<TARGET_FILE:seed_tree> +pe 12 +cldC 4)
  add_test(NAME seed_waves-graph-multinode COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2 $<TARGET_FILE:seed_waves> 400 5 3000 +pe 12 +cldC 4)
  add_test(NAME seed_tree-nolocal-multinode COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2 $<TARGET_FILE:seed_tree> +pe 4 +cldLocalC 0)
  # One seed per PE. One wave, since reports between processes can be late. Long
  # seeds: a PE that is done early gets a seed back from its process instead.
  add_test(NAME seed_waves-each-multinode COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2 $<TARGET_FILE:seed_waves> 0 1 0 200 +pe 4)
  add_test(NAME seed_waves-each-onepe-multinode COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 4 $<TARGET_FILE:seed_waves> 0 1 +pe 4)
  # one seed per PE of a process: none leaves it
  add_test(NAME seed_waves-stay-multinode COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2 $<TARGET_FILE:seed_waves> 2 8 +pe 4)
  add_test(NAME seed_tree-3proc-multinode COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 3 $<TARGET_FILE:seed_tree> +pe 6 +cldStatusPeriod 100)
  # messages that wait count as load
  add_reconverse_executable(seed_messages seed_messages.cpp)
  add_test(NAME seed_messages COMMAND seed_messages +pe 2)
  add_test(NAME seed_messages-multinode COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2 $<TARGET_FILE:seed_messages> +pe 2)
  # The old scheduler takes seeds only when the queue is empty, which it never is
  # here: a busy PE that did not check when seeds arrive would keep them.
  add_test(NAME seed_messages-old COMMAND seed_messages +pe 2 +old-scheduler)
  add_test(NAME seed_messages-spread COMMAND seed_messages spread +pe 4)
  add_test(NAME seed_messages-spread-multinode COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2 $<TARGET_FILE:seed_messages> spread +pe 4)
  # No period ends, so the busy PE sends one status: its queue is empty before
  # the third wave. Without it PE 0 sends no batch in that wave.
  add_test(NAME seed_messages-quiet COMMAND seed_messages +pe 2 +cldSeedStats +cldStatusPeriod 2000000000)
  set_tests_properties(seed_messages-quiet PROPERTIES
    PASS_REGULAR_EXPRESSION "PE 1: created 0 run 0 imported 40 exported 40 remote 0 batches 2 status 1 "
    FAIL_REGULAR_EXPRESSION "Reason: ")
  # Every check is in a new period: the busy PE also tells that its queue grew.
  add_test(NAME seed_messages-timer COMMAND seed_messages +pe 2 +cldSeedStats +cldStatusPeriod 1)
  set_tests_properties(seed_messages-timer PROPERTIES
    PASS_REGULAR_EXPRESSION "PE 1: created 0 run 0 imported 40 exported 40 remote 0 batches 2 status ([2-9]|[1-9][0-9]+) "
    FAIL_REGULAR_EXPRESSION "Reason: ")
  # no period ends: only the status sent at once says that a PE is empty
  add_test(NAME seed_waves-empty COMMAND seed_waves 0 20 +pe 4 +cldStatusPeriod 2000000000)
  # 32000 messages per PE after one seed, and every check is in a new period
  add_test(NAME seed_messages-phase COMMAND seed_messages phase +pe 4 +cldSeedStats +cldStatusPeriod 1)
  set_tests_properties(seed_messages-phase PROPERTIES
    PASS_REGULAR_EXPRESSION "PE 0: created 1 run "
    FAIL_REGULAR_EXPRESSION "Reason: ;status [0-9][0-9][0-9][0-9]")
  add_test(NAME seed_messages-none COMMAND seed_messages none +pe 2 +cldSeedStats +cldStatusPeriod 1)
  set_tests_properties(seed_messages-none PROPERTIES
    PASS_REGULAR_EXPRESSION "PE 1: created 0 run 0 imported 0 exported 0 remote 0 batches 0 status 0 "
    FAIL_REGULAR_EXPRESSION "Reason: ")
  # one check sends a neighbor all it lacks, here in 7 batches
  add_reconverse_executable(seed_burst seed_burst.cpp)
  target_include_directories(seed_burst PRIVATE ${PROJECT_SOURCE_DIR}/src)
  add_test(NAME seed_burst COMMAND seed_burst +pe 2 +cldBatchMax 3)
  # a PE that never had a seed tells the other process that its neighbor has one
  add_test(NAME seed_burst-quiet-multinode COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2 $<TARGET_FILE:seed_burst> quiet +pe 4 +cldSeedStats +cldStatusPeriod 1)
  set_tests_properties(seed_burst-quiet-multinode PROPERTIES
    PASS_REGULAR_EXPRESSION "PE 1: created 0 run 0 imported 0 exported 0 remote 0 batches 0 status [1-9]"
    FAIL_REGULAR_EXPRESSION "Reason: ")
  add_test(NAME seed_tree-options COMMAND seed_tree +pe 4 +cldStatusPeriod 100
           +cldSeedWeight 16 +cldBatchMax 3 +cldImportTop)
  add_test(NAME seed_tree-stats COMMAND seed_tree +pe 2 +cldSeedStats)
  set_tests_properties(seed_tree-stats PROPERTIES
    PASS_REGULAR_EXPRESSION "Seed balancer> PE 1: created [0-9]+ run [0-9]+"
    FAIL_REGULAR_EXPRESSION "Reason: ")
endif()
