add_reconverse_executable(msg_double_free msg_double_free.cpp)

# Messages freed on another PE than the one that allocated them, more than a
# PE holds back: every build, no abort.
foreach(_pes 2 4)
  add_test(NAME msg_double_free_cross_pe_pe${_pes}
           COMMAND msg_double_free cross_pe +pe ${_pes})
  set_tests_properties(msg_double_free_cross_pe_pe${_pes} PROPERTIES
    PASS_REGULAR_EXPRESSION "msg_double_free cross_pe PASS" TIMEOUT 60)
endforeach()
add_test(NAME msg_double_free_cross_pe_history_pe4
         COMMAND msg_double_free cross_pe +pe 4 +msg_free_history 16)
set_tests_properties(msg_double_free_cross_pe_history_pe4 PROPERTIES
  PASS_REGULAR_EXPRESSION "msg_double_free cross_pe PASS" TIMEOUT 60)

if(NOT RECONVERSE_REGION_CHECKS)
  return()
endif()

# Error-checking builds: each case ends in CmiAbort, so the output decides.
function(msg_double_free_abort_test name pattern)
  set(_test msg_double_free_${name})
  string(JOIN " " _args ${ARGN})
  if(WIN32)
    add_test(NAME ${_test}
      COMMAND ${CMAKE_COMMAND} -DPROG=$<TARGET_FILE:msg_double_free>
              "-DARGS=${_args}"
              -P ${PROJECT_SOURCE_DIR}/tests/run_and_capture.cmake)
  else()
    add_test(NAME ${_test}
      COMMAND sh -c "$<TARGET_FILE:msg_double_free> ${_args} 2>&1; true")
  endif()
  set_tests_properties(${_test} PROPERTIES PASS_REGULAR_EXPRESSION "${pattern}"
    FAIL_REGULAR_EXPRESSION "msg_double_free [a-z_]+ FAIL" TIMEOUT 30)
endfunction()

msg_double_free_abort_test(double
  "CmiFree: duplicate free of a message 0x[0-9a-fA-F]+ \\(freed earlier on this PE\\)"
  double +pe 1)
msg_double_free_abort_test(double_pe2
  "CmiFree: duplicate free of a message 0x[0-9a-fA-F]+ \\(freed earlier on this PE\\)"
  double +pe 2)
msg_double_free_abort_test(nested
  "CmiFree: duplicate free of a message 0x[0-9a-fA-F]+ \\(freed earlier on this PE\\)"
  nested +pe 1)
msg_double_free_abort_test(handle
  "CmiHandleMessage: handling a freed message 0x[0-9a-fA-F]+ \\(freed earlier on this PE\\)"
  handle +pe 1)
msg_double_free_abort_test(send
  "CmiSyncSendAndFree: sending a freed message 0x[0-9a-fA-F]+ \\(freed earlier on this PE\\)"
  send +pe 1)
# with the history, the first free's stack comes first
if(WIN32)
  set(_first "was freed earlier on this PE at:")
else()
  set(_first "was freed earlier on this PE at:.*msg_double_free_first_free")
endif()
msg_double_free_abort_test(double_history
  "${_first}.*CmiFree: duplicate free of a message"
  double +pe 1 +msg_free_history 8)
