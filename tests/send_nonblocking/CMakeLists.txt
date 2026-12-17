# A PE sends many messages to a process that is not receiving, and must get
# back from the sends and run its next handler meanwhile (see
# send_nonblocking.cpp). Needs three processes.
# The guarantee is the LCI backend's (queued sends, #348); the LCW backend's
# get waits for the busy destination.
add_reconverse_executable(send_nonblocking send_nonblocking.cpp)
if(RECONVERSE_ENABLE_COMM_LCI2)
  add_test(NAME send_nonblocking-multinode COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 3 $<TARGET_FILE:send_nonblocking> +pe 3)
  set_tests_properties(send_nonblocking-multinode PROPERTIES TIMEOUT 120
    PASS_REGULAR_EXPRESSION "send_nonblocking: PASS")
endif()
