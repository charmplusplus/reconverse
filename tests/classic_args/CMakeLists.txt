add_reconverse_executable(classic_args classic_args.cpp)
# +commap and +idlepoll, classic Converse options that do nothing here, are
# removed from argv with one warning each.
add_test(NAME classic_args COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2
         $<TARGET_FILE:classic_args> +pe 4 +idlepoll +commap 0 keep)
# options given twice
add_test(NAME classic_args-repeat COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2
         $<TARGET_FILE:classic_args> +pe 4 +commap 0 +idlepoll +commap 0-1
         +idlepoll keep)
set_tests_properties(classic_args classic_args-repeat PROPERTIES TIMEOUT 60
  PASS_REGULAR_EXPRESSION "classic_args: ok"
  FAIL_REGULAR_EXPRESSION
    "classic_args: FAIL;commap ignored.*commap ignored;idlepoll ignored.*idlepoll ignored")
