target_include_directories(reconverse PRIVATE .)

# Seed balancer: places messages enqueued with CLD_ANYWHERE (Charm++ chares
# created on CK_PE_ANY). Compiles cldb.<strategy>.cpp.
set(RECONVERSE_SEED_LB "neighborhood" CACHE STRING
    "Seed balancer: neighborhood or rand")
set_property(CACHE RECONVERSE_SEED_LB PROPERTY STRINGS neighborhood rand steal workstealing)

target_sources(reconverse PRIVATE conv-conds.cpp convcore.cpp random.cpp 
                scheduler.cpp scheduler_registry.cpp scheduler_registered.cpp scheduler_randomized.cpp
                scheduler_old.cpp cpuaffinity.cpp mempool.C collectives.cpp
                comm_backend/comm_backend_internal.cpp threads.cpp cldb.${RECONVERSE_SEED_LB}.cpp cldb.cpp cmirdmautils.cpp 
                conv-rdma.cpp conv-topology.cpp msgmgr.cpp queueing.cpp cmishmem.cpp
                conv-taskq.cpp persist-comm.cpp backtrace.cpp futures.cpp memory_usage.cpp
                conv-region.cpp conv-region-attach.cpp conv-region-shm.cpp
                conv-region-device.cpp conv-region-device-native.cpp
                ccs/conv-ccs.cpp ccs/middle-ccs.cpp ccs/ccs-server.cpp
                ccs/ccs-auth.cpp ccs/sockRoutines.cpp rescale/rescale.cpp
                rescale/join.cpp)

# CCS client library: a program outside the parallel job links it to send
# requests to a ++server run. It needs no Converse; ccs-client.cpp includes
# the socket and authentication sources itself.
add_library(ccs-client STATIC ccs/ccs-client.cpp)
target_include_directories(ccs-client PUBLIC ${PROJECT_SOURCE_DIR}/include)
target_include_directories(
  reconverse PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_BINARY_DIR}>
                     $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
                     
add_subdirectory(comm_backend)
# tests/ registers its LCI-only and LCW-only tests on these.
set(RECONVERSE_ENABLE_COMM_LCI2 ${RECONVERSE_ENABLE_COMM_LCI2} PARENT_SCOPE)
set(RECONVERSE_ENABLE_COMM_LCW ${RECONVERSE_ENABLE_COMM_LCW} PARENT_SCOPE)

# configure needs to be called after add_subdirectory(comm_backend)
configure_file(converse_config.h.in
               ${CMAKE_CURRENT_BINARY_DIR}/converse_config.h)
