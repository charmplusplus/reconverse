add_reconverse_executable(lci_args lci_args.cpp)

# Every flag CommBackendLCI uses, in one process (which does not start LCI)
# and in two.
if(RECONVERSE_ENABLE_COMM_LCI2)
  set(_lci_flags +lci_ndevices 2 +mempool_remote_free +nomempool_remote_free
      +lci_poll_yields_to_mr +nolci_poll_yields_to_mr +lci_no_put_signal
      +lci_put_signal_emulate +lci_put_signal_verbose +lci_max_rdv_sends 8
      +lci_post_tries 2 +lci_send_stats)
  add_test(NAME lci_args COMMAND lci_args +pe 2 ${_lci_flags})
  set_tests_properties(lci_args PROPERTIES TIMEOUT 60)
  add_test(NAME lci_args-multinode
           COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2 $<TARGET_FILE:lci_args>
                   +pe 4 ${_lci_flags})
  set_tests_properties(lci_args-multinode PROPERTIES TIMEOUT 60)
endif()
