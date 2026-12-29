add_reconverse_executable(ipc_argv ipc_argv.cpp)
# ConverseInit that returns (usched=1, initret=1, as NAMD calls it) must take
# the options the PEs consumed out of the caller's argv and still act on them.
add_test(NAME ipc_argv COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2
         $<TARGET_FILE:ipc_argv> +pe 4 +ipc +ipcmode shm ++ipccutoff 131072
         ++ipcpoolsize 16777216 +stacksize 1M ++server-port 0
         +show_cpu_topology -expect-cutoff 131072 keep)
# The other spellings and +noipc.
add_test(NAME ipc_argv-noipc COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2
         $<TARGET_FILE:ipc_argv> +pe 4 +ipc +noipc ++ipccutoff=131072
         ++ipcpoolsize16777216 -expect-off keep)
set_tests_properties(ipc_argv ipc_argv-noipc PROPERTIES TIMEOUT 60)
