# CmiWallTimer vs. a stepping system clock (see walltimer_steady.cpp).
# Needs symbol interposition into a preloaded library: Linux and macOS only.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux" OR APPLE)
  add_library(clockshim SHARED clockshim.cpp)
  set_target_properties(clockshim PROPERTIES CXX_STANDARD 11)
  target_link_libraries(clockshim PRIVATE ${CMAKE_DL_LIBS})
  add_reconverse_executable(walltimer_steady walltimer_steady.cpp)
  target_link_libraries(walltimer_steady PRIVATE ${CMAKE_DL_LIBS})
  add_test(NAME walltimer_steady COMMAND walltimer_steady +pe 1)
  if(APPLE)
    set(preload_var DYLD_INSERT_LIBRARIES)
  else()
    set(preload_var LD_PRELOAD)
  endif()
  set_tests_properties(walltimer_steady PROPERTIES TIMEOUT 60
    ENVIRONMENT "${preload_var}=$<TARGET_FILE:clockshim>")
endif()
