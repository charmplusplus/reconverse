add_reconverse_executable(poll_source poll_source.cpp)
add_test(NAME poll_source COMMAND poll_source polled +pe 1)
add_test(NAME poll_source-4pe COMMAND poll_source polled +pe 4)
add_test(NAME poll_source-start COMMAND poll_source start +pe 2)
add_test(NAME poll_source-multinode COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2 $<TARGET_FILE:poll_source> polled +pe 4)
# These two schedulers have no slot table: the call returns 0.
add_test(NAME poll_source-old COMMAND poll_source ignored +pe 2 +old-scheduler)
add_test(NAME poll_source-randomized COMMAND poll_source ignored +pe 2 +randomized_msgq)
