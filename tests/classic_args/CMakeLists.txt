add_reconverse_executable(classic_args classic_args.cpp)
# +commap and +idlepoll, classic Converse options that do nothing here, are
# removed from argv with one warning each. A run sized with +pe prints no +p
# notice.
add_test(NAME classic_args COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2
         $<TARGET_FILE:classic_args> +pe 4 +idlepoll +commap 0 keep)
# options given twice
add_test(NAME classic_args-repeat COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2
         $<TARGET_FILE:classic_args> +pe 4 +commap 0 +idlepoll +commap 0-1
         +idlepoll keep)
set_tests_properties(classic_args classic_args-repeat PROPERTIES TIMEOUT 60
  PASS_REGULAR_EXPRESSION "classic_args: ok"
  FAIL_REGULAR_EXPRESSION
    "classic_args: FAIL;commap ignored.*commap ignored;idlepoll ignored.*idlepoll ignored;means .* PEs per process")

# Run-size errors: process 0 prints one "Error:" line, and every process exits
# with status 1, without a stack trace. The optional arguments are passed to
# expect_refusal.cmake (a launcher, or another FORBID).
function(_classic_refusal name args expect)
  add_test(NAME classic_args-refuse-${name}
           COMMAND ${CMAKE_COMMAND} -DPROG=$<TARGET_FILE:classic_args>
                   ${ARGN} "-DARGS=${args}" "-DEXPECT=Error: ${expect}"
                   -P ${PROJECT_SOURCE_DIR}/tests/rescale_noop/expect_refusal.cmake)
  set_tests_properties(classic_args-refuse-${name} PROPERTIES TIMEOUT 60)
endfunction()
# The classic Charm++ layout options and charmrun's sizes, each with the
# option to use instead, in either spelling (+ or ++).
set(_classic "is a classic Charm\\+\\+ option, not used by Reconverse:")
set(_no_comm_thread "give the size with \\+pe \\(total\\) or \\+ppn \\(per process\\). there is no communication thread in 9\\.0")
set(_launcher "start processes with your launcher \\(lcrun -n, srun, mpirun\\) and give the size with \\+pe \\(total\\) or \\+ppn")
foreach(opt oneWthPerHost oneWthPerSocket oneWthPerCore oneWthPerPU)
  _classic_refusal(${opt} "+${opt} keep" "\\+${opt} ${_classic} ${_no_comm_thread}")
endforeach()
_classic_refusal(plusplus-oneWthPerCore "++oneWthPerCore keep"
  "\\+\\+oneWthPerCore ${_classic} ${_no_comm_thread}")
foreach(opt auto-provision autoProvision)
  _classic_refusal(${opt} "+${opt} keep"
    "\\+${opt} ${_classic} give the size with \\+pe or \\+ppn")
endforeach()
foreach(opt processPerHost processPerSocket processPerCore processPerPU numHosts)
  _classic_refusal(${opt} "++${opt} 2 keep" "\\+\\+${opt} ${_classic} ${_launcher}")
endforeach()
_classic_refusal(plusplus-p "++p 32 keep"
  "\\+\\+p 32 is charmrun's total number of PEs, not used by Reconverse: use \\+pe 32 and start processes with your launcher \\(lcrun -n, srun, mpirun\\)")
_classic_refusal(plusplus-n "++n 4 keep"
  "\\+\\+n 4 is charmrun's number of processes, not used by Reconverse: ${_launcher}")
_classic_refusal(plus-np "+np 4 keep"
  "\\+np 4 is charmrun's number of processes, not used by Reconverse: ${_launcher}")
# ++quiet does not hide the error
_classic_refusal(quiet "++quiet +oneWthPerCore keep"
  "\\+oneWthPerCore ${_classic} ${_no_comm_thread}")
# ++ppn is +ppn, so with +p it is two size options
_classic_refusal(p-and-ppn "+p 32 ++ppn 8 keep"
  "only one of \\+pe, \\+ppn and \\+p may be specified \\(\\+\\+ppn is the same as \\+ppn\\): give the total with \\+pe alone")

# ++ppn, the classic spelling of +ppn, sizes the run
add_test(NAME classic_args-plusplus-ppn COMMAND classic_args ++ppn 2 keep)
set_tests_properties(classic_args-plusplus-ppn PROPERTIES TIMEOUT 60
  PASS_REGULAR_EXPRESSION
    "Starting Reconverse with 1 process, 2 PEs .*classic_args: ok \\(PE 0\\)"
  FAIL_REGULAR_EXPRESSION "classic_args: FAIL;Reason: ")

# +p is PEs per process: one process prints no notice.
add_test(NAME classic_args-p-single COMMAND classic_args +p 2 keep)
set_tests_properties(classic_args-p-single PROPERTIES TIMEOUT 60
  PASS_REGULAR_EXPRESSION "classic_args: ok"
  FAIL_REGULAR_EXPRESSION "classic_args: FAIL;means .* PEs per process;Reason: ")

if(RECONVERSE_ENABLE_COMM_LCI2)
  # In several processes, only process 0 prints the error.
  string(JOIN " " _classic_launcher ${RECONVERSE_TEST_LAUNCHER})
  _classic_refusal(multinode "+oneWthPerCore +pe 4 keep"
    "\\+oneWthPerCore ${_classic} ${_no_comm_thread}"
    "-DLAUNCHER=${_classic_launcher} -n 2"
    "-DFORBID=Fatal signal|Segmentation fault|Stack trace|Error: .*Error: ")
  # ++p N, where +pe N would be refused too
  _classic_refusal(plusplus-p-indivisible "++p 3 keep"
    "\\+\\+p 3 is charmrun's total number of PEs, not used by Reconverse: give the total with \\+pe, as a multiple of the number of processes, and start processes"
    "-DLAUNCHER=${_classic_launcher} -n 2")
  # Several processes given +p: process 0 prints the total, and points to +pe
  # where +pe would accept the same number; nothing with ++quiet or +ppn.
  add_test(NAME classic_args-p-notice COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2
           $<TARGET_FILE:classic_args> +p 4 keep)
  set_tests_properties(classic_args-p-notice PROPERTIES TIMEOUT 60
    PASS_REGULAR_EXPRESSION
      "Reconverse> \\+p 4 means 4 PEs per process \\(8 in all\\); for 4 in total, use \\+pe 4\\..*classic_args: ok \\(PE 0\\)"
    FAIL_REGULAR_EXPRESSION "classic_args: FAIL;Reason: ")
  add_test(NAME classic_args-p-notice-indivisible
           COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2
           $<TARGET_FILE:classic_args> +p 3 keep)
  set_tests_properties(classic_args-p-notice-indivisible PROPERTIES TIMEOUT 60
    PASS_REGULAR_EXPRESSION
      "Reconverse> \\+p 3 means 3 PEs per process \\(6 in all\\)\\..*classic_args: ok \\(PE 0\\)"
    FAIL_REGULAR_EXPRESSION "use \\+pe;classic_args: FAIL;Reason: ")
  add_test(NAME classic_args-p-notice-one COMMAND ${RECONVERSE_TEST_LAUNCHER}
           -n 2 $<TARGET_FILE:classic_args> +p 1 keep)
  set_tests_properties(classic_args-p-notice-one PROPERTIES TIMEOUT 60
    PASS_REGULAR_EXPRESSION
      "Reconverse> \\+p 1 means 1 PE per process \\(2 in all\\)\\..*classic_args: ok \\(PE 0\\)"
    FAIL_REGULAR_EXPRESSION "use \\+pe;classic_args: FAIL;Reason: ")
  add_test(NAME classic_args-p-quiet COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2
           $<TARGET_FILE:classic_args> +p 2 ++quiet keep)
  add_test(NAME classic_args-ppn-no-notice COMMAND ${RECONVERSE_TEST_LAUNCHER}
           -n 2 $<TARGET_FILE:classic_args> +ppn 2 keep)
  set_tests_properties(classic_args-p-quiet classic_args-ppn-no-notice
    PROPERTIES TIMEOUT 60
    FAIL_REGULAR_EXPRESSION "means .* PEs per process;classic_args: FAIL;Reason: ")
endif()
