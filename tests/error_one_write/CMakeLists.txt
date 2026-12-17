# CmiError writes each message with one write: standard error is a datagram
# socket here, so each write arrives as one datagram, and the test checks
# that messages of 600, 1023, 1024 and 1500 bytes each arrive as one (and a
# 600-byte CmiPrintf line, with standard output a datagram socket). With
# vfprintf(stderr), glibc 2.37 and later split a message at every 128 bytes
# and macOS at every 1024. Not on Windows (no AF_UNIX datagrams there).
if(NOT WIN32)
  add_reconverse_executable(error_one_write error_one_write.cpp)
  add_test(NAME error_one_write COMMAND error_one_write)
  set_tests_properties(error_one_write PROPERTIES
    PASS_REGULAR_EXPRESSION "error_one_write PASS"
    FAIL_REGULAR_EXPRESSION "error_one_write FAIL" TIMEOUT 30)
endif()
