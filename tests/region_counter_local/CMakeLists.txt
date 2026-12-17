add_reconverse_executable(region_counter_local region_counter_local.cpp)

# Every case in one process: one PE (origins on the owner's PE) and four.
set(_cases signal put rounds auto local get nocounter combos actions teardown
    batch errors qd early_local queued queued_destroying auto_handler
    contribute landed move inflight)
foreach(_case ${_cases})
  foreach(_pes 1 4)
    add_test(NAME region_counter_local_${_case}_pe${_pes}
             COMMAND region_counter_local ${_case} +pe ${_pes})
    set_tests_properties(region_counter_local_${_case}_pe${_pes} PROPERTIES
      PASS_REGULAR_EXPRESSION "${_case} PASS" TIMEOUT 60)
  endforeach()
endforeach()
# Cases that need other PEs.
set(_cases4 attach attach_all)
if(NOT RECONVERSE_REGION_CHECKS)
  # early contributions are errors where the checks are on (design 4.2)
  list(APPEND _cases4 race race_explicit race_handler race_data
       race_data_explicit queued_early early)
endif()
foreach(_case ${_cases4})
  add_test(NAME region_counter_local_${_case}_pe4
           COMMAND region_counter_local ${_case} +pe 4)
  set_tests_properties(region_counter_local_${_case}_pe4 PROPERTIES
    PASS_REGULAR_EXPRESSION "${_case} PASS" TIMEOUT 60)
endforeach()

# A destroy called on an application message (CmiRegionDestroy's rule):
# reports how often the destroy completed before the origin's registration
# was handled, which is allowed; it documents the behaviour.
add_test(NAME region_counter_local_destroy_order_pe4
         COMMAND region_counter_local destroy_order +pe 4)
add_test(NAME region_counter_local_destroy_order_randomized_pe4
         COMMAND region_counter_local destroy_order +pe 4 +randomized_msgq)
set_tests_properties(region_counter_local_destroy_order_pe4
  region_counter_local_destroy_order_randomized_pe4 PROPERTIES
  PASS_REGULAR_EXPRESSION "destroy_order PASS" TIMEOUT 60)

# Detach callbacks (CmiDetachTarget's done): a batch over two owner PEs, an
# attachment the owner ended and a notice it dropped, and a registration
# that several PEs share. Every build. done_order_new here has no
# registration delay, so it is a smoke test of the callback path: its
# ordering check compares against the delay and cannot fail. The delayed
# entries below test the order.
foreach(_case detach_done_batch detach_done_ended detach_done_shared
        done_order_new)
  add_test(NAME region_counter_local_${_case}_pe4
           COMMAND region_counter_local ${_case} +pe 4)
  set_tests_properties(region_counter_local_${_case}_pe4 PROPERTIES
    PASS_REGULAR_EXPRESSION "${_case} PASS" TIMEOUT 60)
endforeach()
add_test(NAME region_counter_local_detach_done_ended_pe1
         COMMAND region_counter_local detach_done_ended +pe 1)
set_tests_properties(region_counter_local_detach_done_ended_pe1 PROPERTIES
  PASS_REGULAR_EXPRESSION "detach_done_ended PASS" TIMEOUT 60)
if(RECONVERSE_REGION_CHECKS)
  # With each registration held 20 ms (+region_test_registration_delay), a
  # destroy on a message the origin sends right after its detach completes
  # before the registration arrives (the case asserts it does in at least
  # one round); on a message sent from the detach's done callback it never
  # does, also when the notice arrives before the registration.
  add_test(NAME region_counter_local_done_order_old_delay_pe4
           COMMAND region_counter_local done_order_old +pe 4
                   +region_test_registration_delay 20)
  add_test(NAME region_counter_local_done_order_new_delay_pe4
           COMMAND region_counter_local done_order_new +pe 4
                   +region_test_registration_delay 20)
  add_test(NAME region_counter_local_done_order_new_notice_first_pe4
           COMMAND region_counter_local done_order_new +pe 4
                   +region_test_registration_delay 20
                   +region_test_notice_first)
  set_tests_properties(region_counter_local_done_order_old_delay_pe4
    PROPERTIES PASS_REGULAR_EXPRESSION "done_order_old PASS" TIMEOUT 60)
  set_tests_properties(region_counter_local_done_order_new_delay_pe4
    region_counter_local_done_order_new_notice_first_pe4 PROPERTIES
    PASS_REGULAR_EXPRESSION "done_order_new PASS: 4 PEs; in 0 of" TIMEOUT 60)
endif()

# A registration and a notice that reach the owner after their object's
# destroy completed are dropped, and do not count for the objects that
# took the slot and index (error-checking builds, with each registration
# held 200 ms): without the notice first, the origin stays attached and
# the late registrations must be answered with detach requests; with it,
# the origin detaches after the destroys and its notices, which arrive
# first, must be dropped and answered.
if(RECONVERSE_REGION_CHECKS)
  foreach(_pes 1 4)
    add_test(NAME region_counter_local_late_registration_pe${_pes}
             COMMAND region_counter_local late_registration +pe ${_pes}
                     +region_test_registration_delay 200)
    add_test(NAME region_counter_local_late_notice_first_pe${_pes}
             COMMAND region_counter_local late_registration +pe ${_pes}
                     +region_test_registration_delay 200
                     +region_test_notice_first)
    set_tests_properties(region_counter_local_late_registration_pe${_pes}
      region_counter_local_late_notice_first_pe${_pes} PROPERTIES
      PASS_REGULAR_EXPRESSION "late_registration PASS" TIMEOUT 60)
    # the same with the counter ended by CmiCounterMove
    add_test(NAME region_counter_local_late_move_pe${_pes}
             COMMAND region_counter_local late_move +pe ${_pes}
                     +region_test_registration_delay 200)
    add_test(NAME region_counter_local_late_move_notice_first_pe${_pes}
             COMMAND region_counter_local late_move +pe ${_pes}
                     +region_test_registration_delay 200
                     +region_test_notice_first)
    set_tests_properties(region_counter_local_late_move_pe${_pes}
      region_counter_local_late_move_notice_first_pe${_pes} PROPERTIES
      PASS_REGULAR_EXPRESSION "late_move PASS" TIMEOUT 60)
  endforeach()
endif()

# A destroy that waits says what for, once, after +region_destroy_report_s.
# A try whose destroy completed before the origin's registration arrived
# (allowed) is repeated with a new region, so slot and generation vary.
foreach(_pes 1 4)
  add_test(NAME region_counter_local_destroy_wait_pe${_pes}
           COMMAND region_counter_local destroy_wait +pe ${_pes}
                   +region_destroy_report_s 0.2)
  set_tests_properties(region_counter_local_destroy_wait_pe${_pes} PROPERTIES
    PASS_REGULAR_EXPRESSION
    "CmiRegionDestroy of region slot [0-9]+ \\(generation [0-9]+\\) of PE 0 has waited 0.2 s: 1 processes have not detached \\(process 0 first, registered, no notice yet\\).*destroy_wait PASS"
    TIMEOUT 60)
endforeach()

# Cases that end in CmiAbort: the output decides, since the status is a
# signal, and the pattern is a message only the library prints.
function(region_counter_abort_test name pes pattern)
  set(_test region_counter_local_${name}_pe${pes})
  string(JOIN " " _extra ${ARGN})
  if(WIN32)
    add_test(NAME ${_test}
      COMMAND ${CMAKE_COMMAND} -DPROG=$<TARGET_FILE:region_counter_local>
              "-DARGS=${name} +pe ${pes} ${_extra}"
              -P ${PROJECT_SOURCE_DIR}/tests/run_and_capture.cmake)
  else()
    add_test(NAME ${_test}
      COMMAND sh -c "$<TARGET_FILE:region_counter_local> ${name} +pe ${pes} ${_extra} 2>&1; true")
  endif()
  set_tests_properties(${_test} PROPERTIES PASS_REGULAR_EXPRESSION "${pattern}"
    FAIL_REGULAR_EXPRESSION "region_counter_local [a-z_]+ FAIL" TIMEOUT 30)
endfunction()

foreach(_pes 1 4)
  # every build
  region_counter_abort_test(rearm_early ${_pes}
    "re-armed before the round's action started")
  region_counter_abort_test(stale ${_pes} "was destroyed; this target is stale")
  region_counter_abort_test(stale_region ${_pes}
    "CmiPut: region slot [0-9]+ \\(generation [0-9]+\\) of PE 0 was destroyed; this target is stale")
  region_counter_abort_test(detached_handle ${_pes}
    "CmiPut: the attachment was detached already")
  region_counter_abort_test(double_detach ${_pes}
    "CmiDetachTarget: the attachment was detached already")
  region_counter_abort_test(bad_flags ${_pes}
    "CmiCounterCreate: unknown flags 0x100")
  region_counter_abort_test(alloc_null ${_pes}
    "CmiRegionAlloc: out is NULL")
  region_counter_abort_test(table_limit ${_pes}
    "already has 3 counters, the limit" +counter_table 3)
  region_counter_abort_test(detached ${_pes}
    "destroyed this target's counter and detached this process")
  region_counter_abort_test(contribute_destroying ${_pes}
    "CmiCounterContribute: counter [0-9]+ of PE 0 is being destroyed")
  region_counter_abort_test(contribute_zero ${_pes}
    "CmiCounterContribute: a contribution of weight 0 to counter [0-9]+ of PE 0; the weight is at least 1")
  region_counter_abort_test(move_pending ${_pes}
    "CmiCounterMove: counter [0-9]+ \\(generation [0-9]+\\) of PE 0, round 1: the round fired and its action has not started")
  region_counter_abort_test(move_paired ${_pes}
    "CmiCounterMove: counter [0-9]+ of PE 0 was paired in CmiTargetMake with region slot [0-9]+, which is not being destroyed")
  region_counter_abort_test(move_destroying ${_pes}
    "CmiCounterMove: counter [0-9]+ of PE 0 is being destroyed")
  region_counter_abort_test(move_null ${_pes}
    "CmiCounterMove: out is NULL")
  region_counter_abort_test(create_from_flags ${_pes}
    "CmiCounterCreateFrom: flags 0x2, but the migrated counter had 0x0; a counter keeps its flags")
  region_counter_abort_test(create_from_action ${_pes}
    "CmiCounterCreateFrom: the migrated counter had an action, and this one would have none")
  region_counter_abort_test(create_from_state ${_pes}
    "CmiCounterCreateFrom: not a state CmiCounterMove writes \\(word 2, N 0, rounds armed 1, started 0")
  region_counter_abort_test(create_from_auto ${_pes}
    "CmiCounterCreateFrom: not a state CmiCounterMove writes \\(word 0, N 2, rounds armed 1, started 1, flags 0x40000001\\)")
  region_counter_abort_test(create_from_null ${_pes}
    "CmiCounterCreateFrom: the state is NULL")
  region_counter_abort_test(inflight_detached ${_pes}
    "CmiAttachmentInFlight: the attachment was detached already")
  region_counter_abort_test(late_attach ${_pes}
    "destroyed this target's region and detached this process")
  if(RECONVERSE_REGION_CHECKS)
    region_counter_abort_test(early ${_pes}
      "a contribution arrived after the round fired and before the owner re-armed it")
    region_counter_abort_test(round_skip ${_pes}
      "arrived while the owner had armed 1 rounds")
    # an owner-side contribution is count-checked for a counter named in a
    # target
    region_counter_abort_test(contribute_early ${_pes}
      "CmiCounterContribute: counter [0-9]+ \\(generation [0-9]+\\) of PE 0, round 1: a contribution arrived after the round fired and before the owner re-armed it")
    # and keeps the check across a migration (CmiCounterCreateFrom)
    region_counter_abort_test(move_contribute_early ${_pes}
      "CmiCounterContribute: counter [0-9]+ \\(generation [0-9]+\\) of PE 0, round 1: a contribution arrived after the round fired and before the owner re-armed it")
  else()
    # where the checks are off, the early contribution counts toward the
    # next round
    foreach(_case contribute_early move_contribute_early)
      add_test(NAME region_counter_local_${_case}_pe${_pes}
               COMMAND region_counter_local ${_case} +pe ${_pes})
      set_tests_properties(region_counter_local_${_case}_pe${_pes}
        PROPERTIES PASS_REGULAR_EXPRESSION "${_case} PASS" TIMEOUT 60)
    endforeach()
  endif()
endforeach()
foreach(_pes 2 4)
  region_counter_abort_test(wrong_pe ${_pes}
    "the counter belongs to PE 0; call this on that PE")
  region_counter_abort_test(contribute_wrong_pe ${_pes}
    "CmiCounterContribute: the counter belongs to PE 0; call this on that PE")
  region_counter_abort_test(landed_wrong_pe ${_pes}
    "CmiCounterLanded: the counter belongs to PE 0; call this on that PE")
  region_counter_abort_test(landed_uncounted_wrong_pe ${_pes}
    "CmiRegionLandedUncounted: the region belongs to PE 0; call this on that PE")
  region_counter_abort_test(action_pending_wrong_pe ${_pes}
    "CmiCounterActionPending: the counter belongs to PE 0; call this on that PE")
  region_counter_abort_test(move_wrong_pe ${_pes}
    "CmiCounterMove: the counter belongs to PE 0; call this on that PE")
  region_counter_abort_test(value_wrong_pe ${_pes}
    "CmiCounterValue: the counter belongs to PE 0; call this on that PE")
  # either refusal: see the test's comment
  region_counter_abort_test(detach_all_put ${_pes}
    "CmiPut: (the owner, PE 0, destroyed this target's region and detached this process|region slot 0 .generation 0. of PE 0 was destroyed)")
endforeach()
