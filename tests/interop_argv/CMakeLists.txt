# Library (interop) mode: ConverseInit returns to main after the start function,
# and the options the start function consumed, as Charm++'s init does in
# CharmBeginInit, must be gone from main's argv.
add_reconverse_executable(interop_argv interop_argv.cpp)
add_test(NAME interop_argv COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2
         $<TARGET_FILE:interop_argv> +pe 4 +startopt 3 +stacksize 1M
         +startflag keep)
set_tests_properties(interop_argv PROPERTIES TIMEOUT 60)
