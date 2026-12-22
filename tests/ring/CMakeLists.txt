add_reconverse_executable(ring ring.cpp)
add_test(NAME ring COMMAND ring +pe 4)

# Each process runs 4 ranks on 2 LCI devices (ranks 0-1 on device 0, 2-3 on
# device 1), and +backend_poll_thread 4 leaves rank 0 as the only rank that
# polls by that rule. Device 1 must still get a poller (its first thread,
# rank 2): rank 3 sends the exit message on it, and without one the other
# process never receives it and the run hangs (#306).
if(RECONVERSE_ENABLE_COMM_LCI2)
  add_test(NAME ring-backend-poll-thread-multinode
    COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2 $<TARGET_FILE:ring>
            +pe 8 +lci_ndevices 2 +backend_poll_thread 4)
  set_tests_properties(ring-backend-poll-thread-multinode PROPERTIES TIMEOUT 60)
endif()

# One process on a machine with no network LCI can use: LCI is not started,
# so the run does not stop in LCI's initialization.
if(RECONVERSE_ENABLE_COMM_LCI2)
  add_test(NAME ring-one-process-no-network COMMAND ring +pe 2)
  set_tests_properties(ring-one-process-no-network PROPERTIES TIMEOUT 60
    ENVIRONMENT "LCI_ATTR_BACKEND=ofi;FI_PROVIDER=no_such_provider")
endif()

# FI_PROVIDER set in one process only: the locked-memory exchange before LCI
# starts must still be collective (doc/internals/comm-backend.md, "Locked
# memory"). LCI_ATTR_OFI_PROVIDER_NAME gives both processes libfabric's tcp
# provider, as FI_PROVIDER=tcp does for the other tests in CI.
if(RECONVERSE_ENABLE_COMM_LCI2)
  string(JOIN " " _ring_launcher ${RECONVERSE_TEST_LAUNCHER})
  add_test(NAME ring-fi-provider-in-one-process-multinode
    COMMAND sh -c "d=$(mktemp -d) || exit 1; ${_ring_launcher} -n 2 sh ${CMAKE_CURRENT_SOURCE_DIR}/fi_provider_in_one.sh \"$d/first\" $<TARGET_FILE:ring> +pe 4; rc=$?; rmdir \"$d/first\" \"$d\" 2>/dev/null; exit $rc")
  set_tests_properties(ring-fi-provider-in-one-process-multinode PROPERTIES
    TIMEOUT 60 ENVIRONMENT "LCI_ATTR_OFI_PROVIDER_NAME=tcp")
endif()
