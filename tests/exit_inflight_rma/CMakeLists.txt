# Leave gets, puts and puts with signal in flight to the other process's
# registered buffers and exit at once (see exit_inflight_rma.cpp).
# check_exit_rma.sh fails the run if a local completion ran after a
# process's drain, passes it if one ran during a process's drain (something
# was in flight when exit began), and skips it (77) otherwise.
add_reconverse_executable(exit_inflight_rma exit_inflight_rma.cpp)
if(RECONVERSE_ENABLE_COMM_LCI2)
  set(_check sh ${CMAKE_CURRENT_SOURCE_DIR}/check_exit_rma.sh)
  add_test(NAME exit_inflight_rma-multinode
    COMMAND ${_check} ${RECONVERSE_TEST_LAUNCHER} -n 2
            $<TARGET_FILE:exit_inflight_rma> +pe 4 +lci_send_stats)
  # The put with signal as a write, then a zero-length message; two devices
  add_test(NAME exit_inflight_rma-emulated
    COMMAND ${_check} ${RECONVERSE_TEST_LAUNCHER} -n 2
            $<TARGET_FILE:exit_inflight_rma> +pe 4 +lci_send_stats
            +lci_put_signal_emulate +lci_ndevices 2)
  set_tests_properties(exit_inflight_rma-multinode exit_inflight_rma-emulated
    PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77)
endif()
