# More than 1024 urgent messages to one PE, mixed with ordinary ones, from
# other PEs and from the PE itself (reconverse #340 review): per-sender order
# within each kind, urgent ahead of ordinary, with the shared FIFO (default),
# with +thread_queue_per_producer, and under the old scheduler.
# +randomized_msgq reorders on purpose, so it is not run here.
add_reconverse_executable(thread_queue_urgent_mix thread_queue_urgent_mix.cpp)
add_test(NAME thread_queue_urgent_mix COMMAND thread_queue_urgent_mix +pe 8)
add_test(NAME thread_queue_urgent_mix-per_producer
  COMMAND thread_queue_urgent_mix +pe 8 +thread_queue_per_producer)
add_test(NAME thread_queue_urgent_mix-old
  COMMAND thread_queue_urgent_mix +pe 8 +old-scheduler)
set_tests_properties(thread_queue_urgent_mix thread_queue_urgent_mix-per_producer
  thread_queue_urgent_mix-old PROPERTIES TIMEOUT 120
  PASS_REGULAR_EXPRESSION "thread_queue_urgent_mix: PASS")
