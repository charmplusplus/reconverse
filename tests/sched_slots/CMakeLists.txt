add_reconverse_executable(sched_slots sched_slots.cpp)
add_test(NAME sched_slots COMMAND sched_slots +pe 1)
add_test(NAME sched_slots-4pe COMMAND sched_slots +pe 4)
