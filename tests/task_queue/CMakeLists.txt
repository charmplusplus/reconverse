add_reconverse_executable(task_queue task_queue.cpp)
add_test(NAME task_queue COMMAND task_queue +pe 4)
add_test(NAME task_queue-old-scheduler COMMAND task_queue +pe 4 +old-scheduler)
set_tests_properties(task_queue task_queue-old-scheduler PROPERTIES TIMEOUT 60)

# The queue itself, in every build (CMK_TASKQUEUE or not).
add_reconverse_executable(steal_stress steal_stress.cpp)
add_test(NAME task_queue-steal_stress COMMAND steal_stress +pe 1)
set_tests_properties(task_queue-steal_stress PROPERTIES TIMEOUT 120)
# A push into a full queue aborts; run_and_capture.cmake reports the output.
add_test(NAME task_queue-overflow
  COMMAND ${CMAKE_COMMAND} -DPROG=$<TARGET_FILE:steal_stress> "-DARGS=overflow +pe 1"
          -P ${PROJECT_SOURCE_DIR}/tests/run_and_capture.cmake)
set_tests_properties(task_queue-overflow PROPERTIES
  PASS_REGULAR_EXPRESSION "has 1024 tasks waiting"
  FAIL_REGULAR_EXPRESSION "pushed into a full queue;exit status: 0"
  TIMEOUT 30)
