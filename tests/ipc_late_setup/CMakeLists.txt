add_reconverse_executable(ipc_late_setup ipc_late_setup.cpp)
# reconverse #408: processes on one host call CmiMakeIpcManager one after
# another. Forward: the host's first process calls first, and its setup
# messages must not reach a process that has not registered the manager.
add_test(NAME ipc_late_setup COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2
         $<TARGET_FILE:ipc_late_setup> +pe 4)
# Three processes: the first process must wait for both others, not one.
add_test(NAME ipc_late_setup-3proc COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 3
         $<TARGET_FILE:ipc_late_setup> +pe 3)
# The first process calls last: "registered" messages reach it before it has
# a manager.
add_test(NAME ipc_late_setup-reverse COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 3
         $<TARGET_FILE:ipc_late_setup> +pe 3 -reverse)
# Any delivery order must pass.
add_test(NAME ipc_late_setup-randomized COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 3
         $<TARGET_FILE:ipc_late_setup> +pe 3 +randomized_msgq)
set_tests_properties(ipc_late_setup ipc_late_setup-3proc ipc_late_setup-reverse
                     ipc_late_setup-randomized PROPERTIES TIMEOUT 120
                     LABELS samehost)
