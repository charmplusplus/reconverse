# Rescales that remove and add processes (rescale_shrink.cpp), one PE per
# process.
if(NOT RECONVERSE_SHRINK_EXPAND OR CMK_USE_SHMEM OR NOT RECONVERSE_ENABLE_COMM_LCI2)
  return()
endif()
add_reconverse_executable(rescale_shrink rescale_shrink.cpp)
# the same program but for one constant
add_reconverse_executable(rescale_shrink_other rescale_shrink.cpp)
target_compile_definitions(rescale_shrink_other PRIVATE RESCALE_SHRINK_VARIANT=2)
include(FetchContent)
string(JOIN " " _launcher ${RECONVERSE_TEST_LAUNCHER})
if(NOT RECONVERSE_LCI_RECONFIGURE)
  # An LCI without reconfigure_peers (RECONVERSE_RESCALE_LCI2_TAG empty, or an
  # installed one): the request to remove a process is refused.
  add_test(NAME rescale_shrink-refuse-lci-multinode
           COMMAND ${CMAKE_COMMAND} -DPROG=$<TARGET_FILE:rescale_shrink>
                   "-DLAUNCHER=${_launcher} -n 2" "-DARGS=1 +pe 2"
                   "-DEXPECT=rescale_shrink: refused: the communication backend cannot change the set of processes"
                   -DSTATUS=0
                   -P ${CMAKE_CURRENT_SOURCE_DIR}/../rescale_noop/expect_refusal.cmake)
  add_test(NAME rescale_shrink-refuse-lci-abort-multinode
           COMMAND ${CMAKE_COMMAND} -DPROG=$<TARGET_FILE:rescale_shrink>
                   "-DLAUNCHER=${_launcher} -n 2" "-DARGS=1 -askanyway +pe 2"
                   "-DEXPECT=CmiRescaleRequest: the communication backend cannot change the set of processes"
                   -DSTATUS=nonzero
                   -P ${CMAKE_CURRENT_SOURCE_DIR}/../rescale_noop/expect_refusal.cmake)
  set_tests_properties(rescale_shrink-refuse-lci-multinode
                       rescale_shrink-refuse-lci-abort-multinode PROPERTIES
                       TIMEOUT 60 ENVIRONMENT "LCI_ATTR_BACKEND=ofi")
else()
  # LCI over libfabric; its ibv backend cannot change the set of processes.
  # a 4th argument: a line that must come before the others
  function(rescale_shrink_test name procs steps)
    add_test(NAME ${name}
             COMMAND ${CMAKE_COMMAND} -DPROG=$<TARGET_FILE:rescale_shrink>
                     "-DLAUNCHER=${_launcher} -n ${procs}"
                     "-DARGS=${steps} +pe ${procs}"
                     "-DEXPECT=${ARGV3}.*(left after rescale 1.*rescale_shrink: PASS|rescale_shrink: PASS.*left after rescale 1)"
                     -DSTATUS=0
                     -P ${CMAKE_CURRENT_SOURCE_DIR}/../rescale_noop/expect_refusal.cmake)
    set_tests_properties(${name} PROPERTIES TIMEOUT 60
                         ENVIRONMENT "LCI_ATTR_BACKEND=ofi")
  endfunction()
  rescale_shrink_test(rescale_shrink-last-multinode 4 "3")
  rescale_shrink_test(rescale_shrink-interior-multinode 4 "1")
  rescale_shrink_test(rescale_shrink-two-multinode 4 "1,3")
  rescale_shrink_test(rescale_shrink-repeat-multinode 4 "2 1 1")
  rescale_shrink_test(rescale_shrink-pair-multinode 2 "1")
  rescale_shrink_test(rescale_shrink-renumbertwo-multinode 5 "1,2")
  rescale_shrink_test(rescale_shrink-allbut0-multinode 4 "1,2,3")
  # a tree with an interior process besides process 0
  rescale_shrink_test(rescale_shrink-seven-multinode 7 "1 5")
  # a message is queued on PE 3 at the rescale point
  rescale_shrink_test(rescale_shrink-queued-multinode 4 "1 -queued=3"
    "postponed: 1 scheduler queues hold messages")
  # seeds: rand has none waiting, and does not promise every PE one
  if(RECONVERSE_SEED_LB STREQUAL "neighborhood")
    rescale_shrink_test(rescale_shrink-queuedseed-multinode 4 "3 -queuedseed=3"
      "postponed: 1 scheduler queues hold messages")
    rescale_shrink_test(rescale_shrink-seeds-multinode 4 "2 1 -seeds")
  endif()
  if(CMK_TASKQUEUE)
    rescale_shrink_test(rescale_shrink-queuedtask-multinode 4 "1 -queuedtask=3"
      "postponed: 1 scheduler queues hold messages")
  endif()
  # LCI takes the sender's rank from its address, as over efa
  rescale_shrink_test(rescale_shrink-srcrank-multinode 4 "1,3")
  set_tests_properties(rescale_shrink-srcrank-multinode PROPERTIES
                       ENVIRONMENT "LCI_ATTR_BACKEND=ofi;LCI_OFI_RANK_FROM_SRC=1")
endif()

if(RECONVERSE_LCI_RECONFIGURE AND TARGET charm_coordinator)
  # <joining> more processes, started by expand.sh, join the job
  function(rescale_expand_test name procs joining steps)
    add_test(NAME ${name}
             COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/expand.sh ${procs} ${joining}
                     "${_launcher} -n" $<TARGET_FILE:rescale_shrink> "${steps}"
                     $<TARGET_FILE:charm_coordinator>)
    set_tests_properties(${name} PROPERTIES TIMEOUT 60
                         ENVIRONMENT "LCI_ATTR_BACKEND=ofi")
  endfunction()
  rescale_expand_test(rescale_expand-one-multinode 1 1 "+1")
  rescale_expand_test(rescale_expand-two-multinode 2 2 "+2")
  rescale_expand_test(rescale_expand-replace-multinode 3 1 "1+1")
  # two that stay are renumbered while one joins
  rescale_expand_test(rescale_expand-order-multinode 4 2 "1+1 1+1")
  rescale_expand_test(rescale_expand-repeat-multinode 1 3 "+1 +2 1,2")
  rescale_expand_test(rescale_expand-six-multinode 5 1 "+1 2")
  rescale_expand_test(rescale_expand-mixed-multinode 3 2 "1,2+2 1 +0")
  # those that join at the second step have been through fewer rescales
  if(RECONVERSE_SEED_LB STREQUAL "neighborhood")
    rescale_expand_test(rescale_expand-seeds-multinode 1 3 "+1 +2 1,2 -seeds")
  endif()
  # A process that joins binds by its +pemap when it has its PE number, runs
  # unbound with +setcpuaffinity, and starts no CCS server
  if(RECONVERSE_ENABLE_CPU_AFFINITY AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
    rescale_expand_test(rescale_expand-pemap-multinode 2 1
                        "+1 -oncore -distinct +pemap 0-2 +showcpuaffinity")
    # +setcpuaffinity is the job's; the second also has a +pemap of its own
    add_test(NAME rescale_expand-setcpuaffinity-multinode
             COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/expand.sh 2 1 "${_launcher} -n"
                     $<TARGET_FILE:rescale_shrink>
                     "+1 -notopology +showcpuaffinity"
                     $<TARGET_FILE:charm_coordinator> affinity)
    add_test(NAME rescale_expand-jobaffinity-multinode
             COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/expand.sh 2 1 "${_launcher} -n"
                     $<TARGET_FILE:rescale_shrink>
                     "+1 -notopology +showcpuaffinity"
                     $<TARGET_FILE:charm_coordinator> affinity "+pemap 2")
    set_tests_properties(rescale_expand-setcpuaffinity-multinode
                         rescale_expand-jobaffinity-multinode PROPERTIES
                         TIMEOUT 60 ENVIRONMENT "LCI_ATTR_BACKEND=ofi")
    set_tests_properties(rescale_expand-jobaffinity-multinode PROPERTIES
      PASS_REGULAR_EXPRESSION "set PE 2 on node 2 to PU P#2.*rescale_shrink: PASS"
      FAIL_REGULAR_EXPRESSION "expand.sh: exit [1-9]")
    set_tests_properties(rescale_expand-pemap-multinode PROPERTIES
      PASS_REGULAR_EXPRESSION "set PE 2 on node 2 to PU P#2.*rescale_shrink: PASS"
      FAIL_REGULAR_EXPRESSION "a process that joined failed|no PASS line|a false abort")
    set_tests_properties(rescale_expand-setcpuaffinity-multinode PROPERTIES
      PASS_REGULAR_EXPRESSION "newcomer: the job's .setcpuaffinity does not bind.*rescale_shrink: PASS"
      FAIL_REGULAR_EXPRESSION "set PE 2 |a process that joined failed|no PASS line|a false abort")
    # each launch has its own +pemap
    add_test(NAME rescale_expand-ownmap-multinode
             COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/expand.sh 2 1 "${_launcher} -n"
                     $<TARGET_FILE:rescale_shrink> "+1 -oncore -distinct"
                     $<TARGET_FILE:charm_coordinator> ownmap)
    set_tests_properties(rescale_expand-ownmap-multinode PROPERTIES TIMEOUT 60
                         ENVIRONMENT "LCI_ATTR_BACKEND=ofi")
    # those that stay keep their CPUs
    rescale_shrink_test(rescale_shrink-pemap-multinode 4 "1 -distinct +pemap 0-3")
  endif()
  rescale_expand_test(rescale_expand-server-multinode 1 1 "+1 ++server-port 0")
  set_tests_properties(rescale_expand-server-multinode PROPERTIES
    PASS_REGULAR_EXPRESSION "Server IP =.*rescale_shrink: PASS"
    FAIL_REGULAR_EXPRESSION "Server IP =.*Server IP =|a process that joined failed|no PASS line|a false abort")
  # The coordinator is lost: the job can still remove processes
  add_test(NAME rescale_expand-coordgone-multinode
           COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/expand.sh 3 0 "${_launcher} -n"
                   $<TARGET_FILE:rescale_shrink> "1 +0"
                   $<TARGET_FILE:charm_coordinator> gone)
  set_tests_properties(rescale_expand-coordgone-multinode PROPERTIES TIMEOUT 60
    PASS_REGULAR_EXPRESSION "coordinator has gone.*rescale_shrink: PASS"
    FAIL_REGULAR_EXPRESSION "a false abort"
    ENVIRONMENT "LCI_ATTR_BACKEND=ofi")
  # When it stops answering and its connection stays open, the job aborts
  add_test(NAME rescale_expand-coordstopped-multinode
           COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/expand.sh 3 0 "${_launcher} -n"
                   $<TARGET_FILE:rescale_shrink> "1 +0"
                   $<TARGET_FILE:charm_coordinator> stopped)
  set_tests_properties(rescale_expand-coordstopped-multinode PROPERTIES TIMEOUT 90
    PASS_REGULAR_EXPRESSION "the coordinator did not answer within 30 s"
    ENVIRONMENT "LCI_ATTR_BACKEND=ofi")
  # a process that joins gets the job's arguments
  add_test(NAME rescale_expand-options-multinode
           COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/expand.sh 2 2 "${_launcher} -n"
                   $<TARGET_FILE:rescale_shrink> "1+2 -checkoptions"
                   $<TARGET_FILE:charm_coordinator> options)
  set_tests_properties(rescale_expand-options-multinode PROPERTIES TIMEOUT 60
    PASS_REGULAR_EXPRESSION "other arguments than the job, and uses the job's:[^\n]* -joboption.*rescale_shrink: PASS"
    FAIL_REGULAR_EXPRESSION "expand.sh: exit [1-9]"
    ENVIRONMENT "LCI_ATTR_BACKEND=ofi")
  # also those that the backend reads, on which the size of the address depends
  add_test(NAME rescale_expand-devices-multinode
           COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/expand.sh 2 1 "${_launcher} -n"
                   $<TARGET_FILE:rescale_shrink> "+1"
                   $<TARGET_FILE:charm_coordinator> devices)
  set_tests_properties(rescale_expand-devices-multinode PROPERTIES TIMEOUT 60
                       ENVIRONMENT "LCI_ATTR_BACKEND=ofi")
  add_test(NAME rescale_expand-badtoken-multinode
           COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/expand.sh 1 1 "${_launcher} -n"
                   $<TARGET_FILE:rescale_shrink> "+1"
                   $<TARGET_FILE:charm_coordinator> badtoken)
  set_tests_properties(rescale_expand-badtoken-multinode PROPERTIES TIMEOUT 60
    PASS_REGULAR_EXPRESSION "did not join: the coordinator closed the connection.*left after rescale 0"
    ENVIRONMENT "LCI_ATTR_BACKEND=ofi")
  # Processes that do not join: the job ends while one waits; one registers
  # other handlers than the job
  rescale_expand_test(rescale_expand-notjoined-multinode 2 1 "1 -waitonly")
  set_tests_properties(rescale_expand-notjoined-multinode PROPERTIES
    PASS_REGULAR_EXPRESSION "did not join: the job has ended.*rescale_shrink: PASS|rescale_shrink: PASS.*did not join: the job has ended"
    FAIL_REGULAR_EXPRESSION "a process that joined failed|no PASS line|a false abort")
  add_test(NAME rescale_expand-refused-multinode
           COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/expand.sh 2 1 "${_launcher} -n"
                   $<TARGET_FILE:rescale_shrink> "1"
                   $<TARGET_FILE:charm_coordinator> refused)
  set_tests_properties(rescale_expand-refused-multinode PROPERTIES TIMEOUT 60
    PASS_REGULAR_EXPRESSION "did not join: it has .[0-9]+ Converse handlers at its start.*rescale_shrink: PASS"
    FAIL_REGULAR_EXPRESSION "expand.sh: exit [1-9]|REGISTER_NEWCOMER fd="
    ENVIRONMENT "LCI_ATTR_BACKEND=ofi")
  set(_why_otherbuild "build 2., and the job .build 1.")
  set(_why_otherpackets "eager messages of up to [0-9]+ bytes .LCI_ATTR_PACKET_SIZE.., and the job .eager")
  set(_why_otherprovider "network provider sockets .*, and the job .network provider tcp")
  set(_others otherbuild otherpackets)
  # an LCI that names the provider in use, and libfabric's sockets provider
  FetchContent_GetProperties(lci)
  if(lci_POPULATED AND RECONVERSE_AUTOFETCH_LCI2_TAG STREQUAL RECONVERSE_RESCALE_LCI2_TAG)
    add_test(NAME rescale_expand-providerhint-multinode
             COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/expand.sh 2 1 "${_launcher} -n"
                     $<TARGET_FILE:rescale_shrink> "+1"
                     $<TARGET_FILE:charm_coordinator> providerhint)
    set_tests_properties(rescale_expand-providerhint-multinode PROPERTIES TIMEOUT 60
      PASS_REGULAR_EXPRESSION "rescale_shrink: PASS"
      FAIL_REGULAR_EXPRESSION "expand.sh: exit [1-9]|did not join"
      ENVIRONMENT "LCI_ATTR_BACKEND=ofi;FI_PROVIDER=tcp")
    execute_process(COMMAND ${CMAKE_COMMAND} -E env --unset=FI_PROVIDER fi_info -p sockets
                    RESULT_VARIABLE _sockets OUTPUT_QUIET ERROR_QUIET)
    if(_sockets EQUAL 0)
      list(APPEND _others otherprovider)
    else()
      message(STATUS "No rescale_expand-otherprovider test: fi_info lists no sockets provider")
    endif()
  endif()
  foreach(_other ${_others})
    add_test(NAME rescale_expand-${_other}-multinode
             COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/expand.sh 2 1 "${_launcher} -n"
                     $<TARGET_FILE:rescale_shrink> "1"
                     $<TARGET_FILE:charm_coordinator> refused -${_other})
    set_tests_properties(rescale_expand-${_other}-multinode PROPERTIES TIMEOUT 60
      PASS_REGULAR_EXPRESSION "did not join: it has .${_why_${_other}}.*rescale_shrink: PASS"
      FAIL_REGULAR_EXPRESSION "expand.sh: exit [1-9]|REGISTER_NEWCOMER fd="
      ENVIRONMENT "LCI_ATTR_BACKEND=ofi")
  endforeach()
  if(otherprovider IN_LIST _others)
    set_tests_properties(rescale_expand-otherprovider-multinode PROPERTIES
      ENVIRONMENT "LCI_ATTR_BACKEND=ofi;FI_PROVIDER=tcp")
  endif()
  add_test(NAME rescale_expand-otherprogram-multinode
           COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/expand.sh 2 1 "${_launcher} -n"
                   $<TARGET_FILE:rescale_shrink> "1"
                   $<TARGET_FILE:charm_coordinator> refused -start=2)
  set_tests_properties(rescale_expand-otherprogram-multinode PROPERTIES TIMEOUT 60
    PASS_REGULAR_EXPRESSION "did not join: it has .build id [0-9a-f ]+., and the job .build id [0-9a-f ]+.:.*rescale_shrink: PASS"
    FAIL_REGULAR_EXPRESSION "expand.sh: exit [1-9]|REGISTER_NEWCOMER fd="
    ENVIRONMENT "LCI_ATTR_BACKEND=ofi;REFUSED_PROG=$<TARGET_FILE:rescale_shrink_other>")
  # the handler is registered before the process registers with the coordinator
  add_test(NAME rescale_expand-refusedlate-multinode
           COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/expand.sh 2 1 "${_launcher} -n"
                   $<TARGET_FILE:rescale_shrink> "1"
                   $<TARGET_FILE:charm_coordinator> refused -joinhandler)
  set_tests_properties(rescale_expand-refusedlate-multinode PROPERTIES TIMEOUT 60
    PASS_REGULAR_EXPRESSION "did not join: it has .[0-9]+ Converse handlers at its start.*rescale_shrink: PASS"
    FAIL_REGULAR_EXPRESSION "expand.sh: exit [1-9]|REGISTER_NEWCOMER fd="
    ENVIRONMENT "LCI_ATTR_BACKEND=ofi")
  # the handler is registered while the process waits for its admission
  add_test(NAME rescale_expand-waithandler-multinode
           COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/expand.sh 2 1 "${_launcher} -n"
                   $<TARGET_FILE:rescale_shrink> "1"
                   $<TARGET_FILE:charm_coordinator> refused -waithandler)
  set_tests_properties(rescale_expand-waithandler-multinode PROPERTIES TIMEOUT 60
    PASS_REGULAR_EXPRESSION "did not join: a Converse handler was registered while it waited.*rescale_shrink: PASS"
    FAIL_REGULAR_EXPRESSION "expand.sh: exit [1-9]"
    ENVIRONMENT "LCI_ATTR_BACKEND=ofi")
  # A handler that a process that joins lacks: a request that only removes
  # processes is carried out, one that adds some aborts, or its rescale point
  foreach(_when handler start point)
    add_test(NAME rescale_expand-late${_when}-multinode
             COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/expand.sh 3 0 "${_launcher} -n"
                     $<TARGET_FILE:rescale_shrink>
                     "1 +1 -latehandler=${_when} -nowait"
                     $<TARGET_FILE:charm_coordinator>)
    set(_by CmiRescaleRequest)
    if(_when STREQUAL "point")
      set(_by ConverseCleanup)
    endif()
    set_tests_properties(rescale_expand-late${_when}-multinode PROPERTIES
      TIMEOUT 60 ENVIRONMENT "LCI_ATTR_BACKEND=ofi"
      PASS_REGULAR_EXPRESSION "continuing with 2 processes.*${_by}: a Converse handler was registered after the start function")
  endforeach()
  rescale_expand_test(rescale_expand-startrequest-multinode 1 1 "+1 -startrequest")
  add_test(NAME rescale_expand-nocoordinator-multinode
           COMMAND ${CMAKE_COMMAND} -DPROG=$<TARGET_FILE:rescale_shrink>
                   "-DLAUNCHER=${_launcher} -n 2" "-DARGS=+1 -nowait +pe 2"
                   "-DEXPECT=CmiRescaleRequest: the job was started without .coordinator"
                   -DSTATUS=nonzero
                   -P ${CMAKE_CURRENT_SOURCE_DIR}/../rescale_noop/expect_refusal.cmake)
  set_tests_properties(rescale_expand-nocoordinator-multinode PROPERTIES
                       TIMEOUT 60 ENVIRONMENT "LCI_ATTR_BACKEND=ofi")
  # The process that waits dies between the request and the rescale point
  add_test(NAME rescale_expand-gonejoin-multinode
           COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/expand.sh 3 1 "${_launcher} -n"
                   $<TARGET_FILE:rescale_shrink> "1+1"
                   $<TARGET_FILE:charm_coordinator> gonejoin)
  set_tests_properties(rescale_expand-gonejoin-multinode PROPERTIES TIMEOUT 60
    PASS_REGULAR_EXPRESSION "that were to join have gone.*rescale_shrink: PASS with 2 PEs"
    FAIL_REGULAR_EXPRESSION "a false abort"
    ENVIRONMENT "LCI_ATTR_BACKEND=ofi")
  # A process of one launch aborts or is killed: every launch of the job ends.
  # Ranks 0 and 1 are of the first launch, 2 and 3 have joined.
  function(rescale_dies_test name mode joining steps job joined)
    add_test(NAME rescale_expand-${name}-multinode
             COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/expand.sh 2 ${joining}
                     "${_launcher} -n" $<TARGET_FILE:rescale_shrink> "${steps}"
                     $<TARGET_FILE:charm_coordinator> ${mode} "${job}" "${joined}")
    set_tests_properties(rescale_expand-${name}-multinode PROPERTIES TIMEOUT 60
                         ENVIRONMENT "LCI_ATTR_BACKEND=ofi")
  endfunction()
  set(_ended "ended without exiting")
  rescale_dies_test(abortjoined dies 2 "+2 -die=abort:2"
                    "PE 2 aborted: asked to die"
                    "Reason: (PE 2 aborted: )?asked to die")
  rescale_dies_test(killjoined dies 2 "+2 -die=kill:3" ${_ended}
                    "${_ended}|status 137")
  rescale_dies_test(abortfirst dies 2 "+2 -die=abort:0" "asked to die"
                    "PE 0 aborted: asked to die")
  rescale_dies_test(abortsecond dies 2 "+2 -die=abort:1" "asked to die" ${_ended})
  rescale_dies_test(killfirst dies 2 "+2 -die=kill:0" "." ${_ended})
  # one joins at the second step; one after a renumbering
  rescale_dies_test(abortlater dies 2 "+1 +1 -die=abort:3"
                    "PE 3 aborted: asked to die"
                    "Reason: (PE 3 aborted: )?asked to die")
  rescale_dies_test(abortrenumbered dies 2 "1+2 -die=abort:3"
                    "PE 2 aborted: asked to die"
                    "Reason: (PE 2 aborted: )?asked to die")
  # killed between its admission and the barrier of the new processes
  rescale_dies_test(killadmitted stopjoin 1 "+1" ${_ended} "status 137")
  rescale_expand_test(rescale_expand-srcrank-multinode 3 2 "1,2+2 1 +0")
  set_tests_properties(rescale_expand-srcrank-multinode PROPERTIES
                       ENVIRONMENT "LCI_ATTR_BACKEND=ofi;LCI_OFI_RANK_FROM_SRC=1")
endif()
