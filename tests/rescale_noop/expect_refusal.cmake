# Runs a program and checks its output and how it stopped.
#
# cmake -DPROG=<program> ["-DLAUNCHER=<launcher and its arguments>"]
#       "-DARGS=<arguments>" ["-DEXPECT=<regex>"] ["-DSTATUS=0|1|nonzero"]
#       ["-DFORBID=<regex>"] -P expect_refusal.cmake
#
# EXPECT: a regex the output must match (default: the one-PE-per-process
# refusal). STATUS: "1" (default) for a clean refusal, "0" for a run that
# succeeds, "nonzero" for an abort. FORBID: a regex the output must not
# match (default: any sign of a crash; for an expected abort, only a
# segmentation fault).
if(NOT DEFINED EXPECT)
  set(EXPECT "needs one PE per process")
endif()
if(NOT DEFINED STATUS)
  set(STATUS "1")
endif()
if(NOT DEFINED FORBID)
  if(STATUS STREQUAL "1" OR STATUS STREQUAL "0")
    set(FORBID "Fatal signal|Segmentation fault|Stack trace")
  else()
    set(FORBID "Segmentation fault|SIGSEGV")
  endif()
endif()
separate_arguments(launcher NATIVE_COMMAND "${LAUNCHER}")
separate_arguments(args NATIVE_COMMAND "${ARGS}")
execute_process(COMMAND ${launcher} "${PROG}" ${args}
                OUTPUT_VARIABLE out
                ERROR_VARIABLE out
                RESULT_VARIABLE rc)
message("${out}")
message("exit status: ${rc}")
if(NOT out MATCHES "${EXPECT}")
  message(FATAL_ERROR "the expected message is missing: ${EXPECT}")
endif()
if(out MATCHES "${FORBID}")
  message(FATAL_ERROR "the output matches ${FORBID}")
endif()
if(STATUS STREQUAL "1" OR STATUS STREQUAL "0")
  if(NOT rc STREQUAL STATUS)
    message(FATAL_ERROR "exit status ${rc}, expected ${STATUS}")
  endif()
elseif(rc STREQUAL "0")
  message(FATAL_ERROR "exit status 0, expected a failure")
endif()
