# charm_coordinator: the server that holds a shrink/expand job's membership.
# A standalone program; it uses the protocol headers in src/rescale and links
# nothing of reconverse.
add_executable(charm_coordinator coordinator.cpp)
target_include_directories(charm_coordinator PRIVATE ${PROJECT_SOURCE_DIR}/src)
set_target_properties(charm_coordinator PROPERTIES CXX_STANDARD 17)
install(TARGETS charm_coordinator RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
