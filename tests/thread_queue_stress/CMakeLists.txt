# ThreadQueue (src/queue.h) with segments of 1 to 4 slots, under concurrent
# producers, the consumer pushing to itself, and random delays: segment
# boundaries and the free list on nearly every push (reconverse #340 review).
# It uses the queue directly, so it needs src/ and C++17.
add_reconverse_executable(thread_queue_stress thread_queue_stress.cpp)
target_include_directories(thread_queue_stress PRIVATE ${PROJECT_SOURCE_DIR}/src)
set_target_properties(thread_queue_stress PROPERTIES CXX_STANDARD 17)
add_test(NAME thread_queue_stress COMMAND thread_queue_stress +pe 1)
set_tests_properties(thread_queue_stress PROPERTIES TIMEOUT 120
  PASS_REGULAR_EXPRESSION "thread_queue_stress: PASS")
