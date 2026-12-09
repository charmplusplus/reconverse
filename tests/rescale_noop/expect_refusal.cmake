# Runs a rescalable program with several PEs per process and checks that it
# is refused cleanly: the refusal message, exit status 1 (not a signal), and
# no crash report from any process.
#
# cmake -DPROG=<program> "-DLAUNCHER=<launcher and its arguments>" \
#       "-DARGS=<arguments>" -P expect_refusal.cmake
separate_arguments(launcher NATIVE_COMMAND "${LAUNCHER}")
separate_arguments(args NATIVE_COMMAND "${ARGS}")
execute_process(COMMAND ${launcher} "${PROG}" ${args}
                OUTPUT_VARIABLE out
                ERROR_VARIABLE out
                RESULT_VARIABLE rc)
message("${out}")
message("exit status: ${rc}")
if(NOT out MATCHES "needs one PE per process")
  message(FATAL_ERROR "the refusal message is missing")
endif()
if(out MATCHES "Fatal signal|Segmentation fault|Stack trace")
  message(FATAL_ERROR "a process crashed while refusing the run")
endif()
if(NOT rc STREQUAL "1")
  message(FATAL_ERROR "exit status ${rc}, expected 1")
endif()
