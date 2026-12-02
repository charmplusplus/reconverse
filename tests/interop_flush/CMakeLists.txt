# Library (interop) mode: a process leaving its scheduler pass hands over the
# sends its backend still holds (see interop_flush.cpp). Needs three processes.
add_reconverse_executable(interop_flush interop_flush.cpp)
add_test(NAME interop_flush-multinode COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 3 $<TARGET_FILE:interop_flush> +pe 3 +lci_max_rdv_sends 1)
set_tests_properties(interop_flush-multinode PROPERTIES TIMEOUT 120
  PASS_REGULAR_EXPRESSION "interop_flush: PASS")
