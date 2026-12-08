# The coordinator protocol over local TCP, with no job: a client process plays
# every member of one (see test_client.cpp).
find_package(Threads REQUIRED)
add_executable(coordinator_test_client test_client.cpp)
target_include_directories(coordinator_test_client PRIVATE ${PROJECT_SOURCE_DIR}/src)
target_link_libraries(coordinator_test_client PRIVATE Threads::Threads)
set_target_properties(coordinator_test_client PROPERTIES CXX_STANDARD 17)
add_test(NAME coordinator
         COMMAND sh ${CMAKE_CURRENT_SOURCE_DIR}/run_coordinator.sh
                 $<TARGET_FILE:charm_coordinator>
                 $<TARGET_FILE:coordinator_test_client>)
set_tests_properties(coordinator PROPERTIES TIMEOUT 60)
