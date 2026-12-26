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
  add_test(NAME seed_tree-3proc-multinode COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 3 $<TARGET_FILE:seed_tree> +pe 6 +cldStatusInterval 100)
  # messages that wait count as load
  add_reconverse_executable(seed_messages seed_messages.cpp)
  add_test(NAME seed_messages COMMAND seed_messages +pe 2)
  add_test(NAME seed_messages-multinode COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2 $<TARGET_FILE:seed_messages> +pe 2)
  add_test(NAME seed_tree-options COMMAND seed_tree +pe 4 +cldStatusInterval 100
           +cldBalancePeriod 4 +cldSeedWeight 16 +cldBatchMax 3 +cldImportTop)
  add_test(NAME seed_tree-stats COMMAND seed_tree +pe 2 +cldSeedStats)
  set_tests_properties(seed_tree-stats PROPERTIES
    PASS_REGULAR_EXPRESSION "Seed balancer> PE 1: created [0-9]+ run [0-9]+"
    FAIL_REGULAR_EXPRESSION "Reason: ")
endif()
