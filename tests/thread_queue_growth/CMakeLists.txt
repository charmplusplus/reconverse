# Repeated bursts into a busy PE's thread queue must reuse the segments the
# first burst needed (reconverse #340 review), under each scheduler, from
# other PEs and from the PE itself (also at +pe 1). +randomized_msgq reorders
# on purpose, so it runs with the order check off; with
# +thread_queue_per_producer only delivery is checked.
add_reconverse_executable(thread_queue_growth thread_queue_growth.cpp)
add_test(NAME thread_queue_growth COMMAND thread_queue_growth +pe 8 remote 6 20000)
add_test(NAME thread_queue_growth-self COMMAND thread_queue_growth +pe 1 self 6 50000)
add_test(NAME thread_queue_growth-old
  COMMAND thread_queue_growth +pe 8 +old-scheduler remote 6 20000)
add_test(NAME thread_queue_growth-randomized
  COMMAND thread_queue_growth +pe 8 +randomized_msgq remote 6 20000 0)
add_test(NAME thread_queue_growth-per_producer
  COMMAND thread_queue_growth +pe 8 +thread_queue_per_producer remote 6 20000)
set_tests_properties(thread_queue_growth thread_queue_growth-self
  thread_queue_growth-old thread_queue_growth-randomized
  thread_queue_growth-per_producer PROPERTIES TIMEOUT 120
  PASS_REGULAR_EXPRESSION "thread_queue_growth: PASS")
