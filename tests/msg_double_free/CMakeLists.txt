add_reconverse_executable(msg_double_free msg_double_free.cpp)

# Cases that must not abort, in every build.
function(msg_double_free_pass_test name)
  set(_test msg_double_free_${name})
  add_test(NAME ${_test} COMMAND msg_double_free ${ARGN})
  set_tests_properties(${_test} PROPERTIES
    PASS_REGULAR_EXPRESSION "msg_double_free [a-z_]+ PASS" TIMEOUT 60)
endfunction()
# Messages freed on another PE than the one that allocated them, more than a
# PE holds back.
msg_double_free_pass_test(cross_pe_pe2 cross_pe +pe 2)
msg_double_free_pass_test(cross_pe_pe4 cross_pe +pe 4)
msg_double_free_pass_test(cross_pe_history_pe4 cross_pe +pe 4
                          +msg_free_history 16)
msg_double_free_pass_test(reference reference +pe 1)
# CmiHandleMessage gets thread resume tokens, which are not from CmiAlloc.
msg_double_free_pass_test(thread_resume thread_resume +pe 1)

if(NOT RECONVERSE_REGION_CHECKS)
  return()
endif()

# Error-checking builds: each case ends in CmiAbort, so the output decides.
# One process: through sh, since ctest reports the abort signal as an
# exception that a pass pattern does not override.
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

# Two processes: the launcher exits with a status, not a signal.
function(msg_double_free_abort_test_2proc name pattern)
  set(_test msg_double_free_${name})
  add_test(NAME ${_test} COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2
           $<TARGET_FILE:msg_double_free> ${ARGN})
  set_tests_properties(${_test} PROPERTIES PASS_REGULAR_EXPRESSION "${pattern}"
    FAIL_REGULAR_EXPRESSION "msg_double_free [a-z_]+ FAIL" TIMEOUT 60)
endfunction()

set(_dup "CmiFree: duplicate free of a message [0-9a-fA-Fx]+")
set(_here "\\(freed earlier on this PE\\)")
msg_double_free_abort_test(double "${_dup} ${_here}" double +pe 1)
# These two need the held blocks: without them the allocator reuses the block.
msg_double_free_abort_test(double_realloc "${_dup} ${_here}"
                           double_realloc +pe 1)
msg_double_free_abort_test(double_window "${_dup} ${_here}"
                           double_window +pe 1)
msg_double_free_abort_test(nested "${_dup} ${_here}" nested +pe 1)
msg_double_free_abort_test(send
  "CmiSyncSendAndFree: sending a freed message [0-9a-fA-Fx]+ ${_here}"
  send +pe 1)
# Freed first on PE 1, again on PE 0: not "on this PE".
msg_double_free_abort_test(double_cross "${_dup} \\(freed earlier\\)"
                           double_cross +pe 2)
msg_double_free_abort_test(double_cross_history "${_dup} \\(freed earlier\\)"
                           double_cross +pe 2 +msg_free_history 8)
set_property(TEST msg_double_free_double_cross_history APPEND PROPERTY
  FAIL_REGULAR_EXPRESSION "on this PE at:")
# One process: the channel is local, so the message is an ordinary one.
msg_double_free_abort_test(persistent_pe2 "${_dup} ${_here}"
                           persistent +pe 2)
msg_double_free_abort_test_2proc(persistent_2proc
  "CmiFree: duplicate free of a persistent receive buffer [0-9a-fA-Fx]+"
  persistent +pe 2)
# The receiver checks that the message is a pool block, so the two processes
# must share a host.
msg_double_free_abort_test_2proc(ipc "${_dup} \\(freed earlier\\)"
                                 ipc +pe 2 +ipc)
set_tests_properties(msg_double_free_ipc PROPERTIES LABELS samehost)
# The user's free and the send's own free, in either order.
msg_double_free_abort_test_2proc(send_remote_free
  "${_dup} \\(freed earlier( on this PE)?\\)" send_remote_free +pe 2)
# with the history, the first free's stack comes first
if(WIN32)
  set(_first "was freed earlier on this PE at:")
else()
  set(_first "was freed earlier on this PE at:.*msg_double_free_first_free")
endif()
msg_double_free_abort_test(double_history
  "${_first}.*CmiFree: duplicate free of a message"
  double +pe 1 +msg_free_history 8)
