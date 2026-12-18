# A crash must leave a stack trace on stderr that names the function the
# program was in and each of its callers. In an optimized build each function
# on the way down ends in a call that never returns, so its frame's return
# address is the first byte of the next function; the regexes catch a lookup
# that names that neighbour instead. (On macOS the segv trace starts at
# middle: the faulting frame itself is lost there.)
#
# Both runs end with a signal, which ctest reports as an exception no matter
# what PASS_REGULAR_EXPRESSION says, so a shell wrapper swallows the status
# and the output alone decides. Windows has no sh; a CMake script does the
# same job there.
add_reconverse_executable(backtrace backtrace.cpp)
# An exception nothing catches ends the run through the terminate handler's
# CmiAbort, on PE 0 and on a worker PE (backtrace-throw-worker; per thread
# under MSVC), and in a run of two processes.
set(_throw_tests)
if(WIN32)
  add_test(NAME backtrace-abort
    COMMAND ${CMAKE_COMMAND} -DPROG=$<TARGET_FILE:backtrace> "-DARGS=+pe 1"
            -P ${PROJECT_SOURCE_DIR}/tests/run_and_capture.cmake)
  add_test(NAME backtrace-segv
    COMMAND ${CMAKE_COMMAND} -DPROG=$<TARGET_FILE:backtrace> "-DARGS=+pe 1 segv"
            -P ${PROJECT_SOURCE_DIR}/tests/run_and_capture.cmake)
  add_test(NAME backtrace-throw
    COMMAND ${CMAKE_COMMAND} -DPROG=$<TARGET_FILE:backtrace> "-DARGS=+pe 1 throw"
            -P ${PROJECT_SOURCE_DIR}/tests/run_and_capture.cmake)
  add_test(NAME backtrace-throw-worker
    COMMAND ${CMAKE_COMMAND} -DPROG=$<TARGET_FILE:backtrace>
            "-DARGS=+pe 2 throw_last"
            -P ${PROJECT_SOURCE_DIR}/tests/run_and_capture.cmake)
  list(APPEND _throw_tests backtrace-throw backtrace-throw-worker)
else()
  add_test(NAME backtrace-abort
    COMMAND sh -c "$<TARGET_FILE:backtrace> +pe 1 2>&1; true")
  add_test(NAME backtrace-segv
    COMMAND sh -c "$<TARGET_FILE:backtrace> +pe 1 segv 2>&1; true")
  add_test(NAME backtrace-throw
    COMMAND sh -c "$<TARGET_FILE:backtrace> +pe 1 throw 2>&1; true")
  add_test(NAME backtrace-throw-worker
    COMMAND sh -c "$<TARGET_FILE:backtrace> +pe 2 throw_last 2>&1; true")
  list(APPEND _throw_tests backtrace-throw backtrace-throw-worker)
  if(RECONVERSE_ENABLE_COMM_LCI2)
    list(JOIN RECONVERSE_TEST_LAUNCHER " " _bt_launcher)
    add_test(NAME backtrace-throw-2proc
      COMMAND sh -c "${_bt_launcher} -n 2 $<TARGET_FILE:backtrace> +pe 2 throw_last 2>&1; true")
    list(APPEND _throw_tests backtrace-throw-2proc)
  endif()
endif()
set_tests_properties(${_throw_tests} PROPERTIES
  PASS_REGULAR_EXPRESSION
  "uncaught C\\+\\+ exception: backtrace test: deliberate exception"
  FAIL_REGULAR_EXPRESSION "terminat(e called|ing due to)" TIMEOUT 30)
set_tests_properties(backtrace-abort PROPERTIES
  PASS_REGULAR_EXPRESSION
  "Stack trace.*backtrace_test_leaf.*backtrace_test_middle.*mymain" TIMEOUT 30)
set_tests_properties(backtrace-segv PROPERTIES
  PASS_REGULAR_EXPRESSION
  "Fatal signal.*SIGSEGV.*backtrace_test_middle.*mymain" TIMEOUT 30)
