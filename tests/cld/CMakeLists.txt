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
if(RECONVERSE_SEED_LB STREQUAL "neighborhood")
  # more PEs than +cldC + 1, so that the graph is not the clique
  add_test(NAME seed_tree-graph COMMAND seed_tree +pe 8 +cldC 2)
  add_test(NAME seed_tree-options COMMAND seed_tree +pe 4 +cldStatusInterval 100
           +cldBalancePeriod 4 +cldSeedWeight 16 +cldBatchMax 3 +cldCopyAtDest)
  add_test(NAME seed_tree-nobatch COMMAND seed_tree +pe 4 +cldNoBatch)
  add_test(NAME seed_tree-stats COMMAND seed_tree +pe 2 +cldSeedStats)
  set_tests_properties(seed_tree-stats PROPERTIES PASS_REGULAR_EXPRESSION
                       "Seed balancer> PE 1: created [0-9]+ run [0-9]+")
  add_test(NAME seed_tree-zcremote COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2
           $<TARGET_FILE:seed_tree> +pe 4 +cldZCRemote)
endif()
