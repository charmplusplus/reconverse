# The coordinator protocol over local TCP, with no job: a client process plays
# every member of one (see test_client.cpp). Once as reconverse uses the
# coordinator, and once with --push-reconfig.
find_package(Threads REQUIRED)
add_executable(coordinator_test_client test_client.cpp)
target_include_directories(coordinator_test_client PRIVATE ${PROJECT_SOURCE_DIR}/src)
target_link_libraries(coordinator_test_client PRIVATE Threads::Threads)
set_target_properties(coordinator_test_client PROPERTIES CXX_STANDARD 17)
set(_coord_run sh ${CMAKE_CURRENT_SOURCE_DIR}/run_coordinator.sh
    $<TARGET_FILE:charm_coordinator> $<TARGET_FILE:coordinator_test_client>)
add_test(NAME coordinator COMMAND ${_coord_run})
add_test(NAME coordinator-push-reconfig COMMAND ${_coord_run} --push-reconfig)
set_tests_properties(coordinator coordinator-push-reconfig PROPERTIES TIMEOUT 60)
