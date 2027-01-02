# Origins in every locality: the owner's PE, its process's other PEs, and
# the other process's PEs (with two processes).
add_reconverse_executable(region_counter_mixed region_counter_mixed.cpp)

set(_cases mixed signal get nocounter reuse zero detach_done contribute landed
    move inflight)
set(_tests)
foreach(_case ${_cases})
  add_test(NAME region_counter_mixed_${_case}_1proc
    COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 1
            $<TARGET_FILE:region_counter_mixed> ${_case} +pe 4)
  add_test(NAME region_counter_mixed_${_case}_2proc
    COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2
            $<TARGET_FILE:region_counter_mixed> ${_case} +pe 4)
  set_tests_properties(region_counter_mixed_${_case}_1proc
    region_counter_mixed_${_case}_2proc PROPERTIES
    PASS_REGULAR_EXPRESSION "${_case} PASS" TIMEOUT 120)
endforeach()

# Attach, transfer and detach cycles with the transfers in flight at the
# detach, two processes of four PEs: the notice that waits for the last
# completion. Error-checking builds widen the race with a delay in each
# completion; production builds run without one.
if(RECONVERSE_REGION_CHECKS)
  set(_delay +region_test_completion_delay 50 rounds=2000)
else()
  set(_delay rounds=1000)
endif()
add_test(NAME region_counter_mixed_detach_stress_2proc
  COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2 $<TARGET_FILE:region_counter_mixed>
          detach_stress +pe 8 ${_delay})
add_test(NAME region_counter_mixed_detach_stress_1proc
  COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 1 $<TARGET_FILE:region_counter_mixed>
          detach_stress +pe 4 rounds=500)
set_tests_properties(region_counter_mixed_detach_stress_2proc
  region_counter_mixed_detach_stress_1proc PROPERTIES
  PASS_REGULAR_EXPRESSION "detach_stress PASS" TIMEOUT 120)

# The teardown with detach callbacks, with each registration held 50 ms
# (error-checking builds): the origins' puts land before their
# registrations, and their notices follow the registrations, or, with
# +region_test_notice_first, arrive before them. The first also delays each
# completion, so that more notices wait for puts in flight. The owner fails
# the case if a destroy completes less than the delay after it started the
# origins: such a destroy did not wait for their registrations.
if(RECONVERSE_REGION_CHECKS)
  add_test(NAME region_counter_mixed_detach_done_delay_2proc
    COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2 $<TARGET_FILE:region_counter_mixed>
            detach_done +pe 4 +region_test_registration_delay 50
            +region_test_completion_delay 50)
  add_test(NAME region_counter_mixed_detach_done_notice_first_2proc
    COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2 $<TARGET_FILE:region_counter_mixed>
            detach_done +pe 4 +region_test_registration_delay 50
            +region_test_notice_first)
  set_tests_properties(region_counter_mixed_detach_done_delay_2proc
    region_counter_mixed_detach_done_notice_first_2proc PROPERTIES
    PASS_REGULAR_EXPRESSION "detach_done PASS" TIMEOUT 120)
endif()

# Registrations, or notices first, that reach the owner after their
# objects' destroys (error-checking builds, each registration held 200 ms).
if(RECONVERSE_REGION_CHECKS)
  foreach(_n 1 2)
    add_test(NAME region_counter_mixed_late_registration_${_n}proc
      COMMAND ${RECONVERSE_TEST_LAUNCHER} -n ${_n}
              $<TARGET_FILE:region_counter_mixed> late_registration +pe 4
              +region_test_registration_delay 200)
    add_test(NAME region_counter_mixed_late_notice_first_${_n}proc
      COMMAND ${RECONVERSE_TEST_LAUNCHER} -n ${_n}
              $<TARGET_FILE:region_counter_mixed> late_registration +pe 4
              +region_test_registration_delay 200 +region_test_notice_first)
    set_tests_properties(region_counter_mixed_late_registration_${_n}proc
      region_counter_mixed_late_notice_first_${_n}proc PROPERTIES
      PASS_REGULAR_EXPRESSION "late_registration PASS" TIMEOUT 120)
  endforeach()
  # the same with the counter ended by CmiCounterMove
  foreach(_first "" +region_test_notice_first)
    if(_first)
      set(_name region_counter_mixed_late_move_notice_first_2proc)
    else()
      set(_name region_counter_mixed_late_move_2proc)
    endif()
    add_test(NAME ${_name}
      COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2
              $<TARGET_FILE:region_counter_mixed> late_move +pe 4
              +region_test_registration_delay 200 ${_first})
    set_tests_properties(${_name} PROPERTIES
      PASS_REGULAR_EXPRESSION "late_move PASS" TIMEOUT 120)
  endforeach()
endif()

# QD counts a contribution to another process's counter with no action as
# created at issue and processed where it lands: through a put with signal
# (or a message where there is none) and a CmiSignal, then all as messages.
add_test(NAME region_counter_mixed_qd_remote_2proc
  COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2 $<TARGET_FILE:region_counter_mixed>
          qd_remote +pe 2)
add_test(NAME region_counter_mixed_qd_remote_nordma
  COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2 $<TARGET_FILE:region_counter_mixed>
          qd_remote +pe 2 +nordma)
set_tests_properties(region_counter_mixed_qd_remote_2proc
  region_counter_mixed_qd_remote_nordma PROPERTIES
  PASS_REGULAR_EXPRESSION "qd_remote PASS.*QD balanced at 8" TIMEOUT 60)

# A destroy after an owner-side contribution (CmiCounterContribute) waits
# for the put that the origin's notice reported. The put travels as a
# message, with +nordma or within +put_message_max_bytes, and waits behind
# a backlog on the owner PE while the notice and the origin's done message,
# both urgent, are handled first.
add_test(NAME region_counter_mixed_contribute_destroy_nordma
  COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2 $<TARGET_FILE:region_counter_mixed>
          contribute_destroy +pe 4 +nordma)
add_test(NAME region_counter_mixed_contribute_destroy_message
  COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2 $<TARGET_FILE:region_counter_mixed>
          contribute_destroy +pe 4 +put_message_max_bytes 4096)
set_tests_properties(region_counter_mixed_contribute_destroy_nordma
  region_counter_mixed_contribute_destroy_message PROPERTIES
  TIMEOUT 120 PASS_REGULAR_EXPRESSION "contribute_destroy PASS")

# The ways data travels between processes, on the case that uses them all.
# Every put a message: no one-sided support.
add_test(NAME region_counter_mixed_nordma
  COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2 $<TARGET_FILE:region_counter_mixed>
          mixed +pe 4 +nordma +region_verbose)
set_tests_properties(region_counter_mixed_nordma PROPERTIES TIMEOUT 120
  PASS_REGULAR_EXPRESSION "in one message with its signal.*mixed PASS")
# The count of transfers in flight per attachment when every put is a
# message (never counted) and every get a request and a reply (counted until
# the reply, which runs after the handler that issued the origin's 4 gets,
# so all 4 are seen in flight).
add_test(NAME region_counter_mixed_inflight_nordma
  COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2 $<TARGET_FILE:region_counter_mixed>
          inflight +pe 4 +nordma)
set_tests_properties(region_counter_mixed_inflight_nordma PROPERTIES
  TIMEOUT 120
  PASS_REGULAR_EXPRESSION "inflight PASS: .*at most 0 puts and 4 gets")
# A detached handle is reused only once its transfers have completed: with
# +nordma a get is a request and a reply, whose reply runs on the origin's
# PE only after the handler that issued the get, so the get is in flight
# through the 4096 detaches after which its handle would come back.
add_test(NAME region_counter_mixed_reuse_inflight_nordma
  COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2 $<TARGET_FILE:region_counter_mixed>
          reuse_inflight +pe 4 +nordma)
set_tests_properties(region_counter_mixed_reuse_inflight_nordma PROPERTIES
  TIMEOUT 120 PASS_REGULAR_EXPRESSION "reuse_inflight PASS")
# The get fallback (a request and a reply) and puts without a counter in
# messages: no one-sided support.
add_test(NAME region_counter_mixed_get_nordma
  COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2 $<TARGET_FILE:region_counter_mixed>
          get +pe 4 +nordma)
add_test(NAME region_counter_mixed_nocounter_nordma
  COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2 $<TARGET_FILE:region_counter_mixed>
          nocounter +pe 4 +nordma)
set_tests_properties(region_counter_mixed_get_nordma PROPERTIES TIMEOUT 120
  PASS_REGULAR_EXPRESSION "get PASS")
set_tests_properties(region_counter_mixed_nocounter_nordma PROPERTIES
  TIMEOUT 120 PASS_REGULAR_EXPRESSION "nocounter PASS")
# The teardown with detach callbacks when every put is a message: the
# notices and the owner's replies behind them.
add_test(NAME region_counter_mixed_detach_done_nordma
  COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2 $<TARGET_FILE:region_counter_mixed>
          detach_done +pe 4 +nordma)
set_tests_properties(region_counter_mixed_detach_done_nordma PROPERTIES
  TIMEOUT 120 PASS_REGULAR_EXPRESSION "detach_done PASS")
# The other processes through the shared-memory pool: messages there, puts
# still over the network. The origins report how many messages they sent
# through the pool, which must not be none.
add_test(NAME region_counter_mixed_ipc
  COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2 $<TARGET_FILE:region_counter_mixed>
          mixed +pe 4 +ipc)
set_tests_properties(region_counter_mixed_ipc PROPERTIES TIMEOUT 120
  PASS_REGULAR_EXPRESSION
  "mixed PASS: .*; [1-9][0-9]* messages through the IPC pool")
# Regions of both kinds sharing one counter (mem=both), in one process and
# between two processes without +ipc, where CmiRegionAlloc's memory is
# ordinary memory.
foreach(_case mixed get nocounter reuse)
  add_test(NAME region_counter_mixed_${_case}_both_1proc
    COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 1
            $<TARGET_FILE:region_counter_mixed> ${_case} mem=both +pe 4)
  add_test(NAME region_counter_mixed_${_case}_both_2proc
    COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2
            $<TARGET_FILE:region_counter_mixed> ${_case} mem=both +pe 4
            +region_verbose)
  set_tests_properties(region_counter_mixed_${_case}_both_1proc
    region_counter_mixed_${_case}_both_2proc PROPERTIES
    PASS_REGULAR_EXPRESSION "${_case} PASS" TIMEOUT 120
    FAIL_REGULAR_EXPRESSION "through shared memory|through xpmem")
endforeach()

# Two processes on one host with +ipc (design 5.2 (b), 6). Every counter is
# in its owner's shared counter area, which the other process decrements
# directly; CmiRegionAlloc's regions are in the owner's region arena, which
# it copies into and out of; CmiRegionCreate's are user memory, reached
# through the network in shm mode. With mem=both one counter receives, in
# one round, contributions from its own PE, another PE of its process,
# shared memory and the network. The verbose lines say which way went.
set(_arena "travels through shared memory \\(region arena\\)")
set(_net "travels (as a put with signal|in one message with its signal)")
set(_shsig "a CmiSignal to process 0 decrements the counter through shared memory")
# The verbose lines come from the host peer (process 1) and the PASS line
# from process 0. The launcher relays each process's output separately, so
# the PASS line can come before, between or after them (in CI, qd_remote,
# which takes 0.2 s, printed it first). region_any_order(out a b [c]) sets
# out to a pattern that matches a, b and c in any order.
function(region_any_order out)
  list(LENGTH ARGN n)
  if(n EQUAL 2)
    list(GET ARGN 0 a)
    list(GET ARGN 1 b)
    set(r "(${a}.*${b}|${b}.*${a})")
  elseif(n EQUAL 3)
    list(GET ARGN 0 a)
    list(GET ARGN 1 b)
    list(GET ARGN 2 c)
    set(r "(${a}.*${b}.*${c}|${a}.*${c}.*${b}|${b}.*${a}.*${c}")
    string(APPEND r "|${b}.*${c}.*${a}|${c}.*${a}.*${b}|${c}.*${b}.*${a})")
  else()
    message(FATAL_ERROR "region_any_order takes 2 or 3 patterns, not ${n}")
  endif()
  set(${out} "${r}" PARENT_SCOPE)
endfunction()
# lines: the verbose lines the case must print, as a list of one or two
# patterns.
function(region_counter_samehost_test name case lines)
  add_test(NAME region_counter_mixed_${name}
    COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2
            $<TARGET_FILE:region_counter_mixed> ${case} +pe 4 +ipc
            +region_verbose ${ARGN})
  region_any_order(_pass ${lines} "${case} PASS")
  set_tests_properties(region_counter_mixed_${name} PROPERTIES TIMEOUT 120
    PASS_REGULAR_EXPRESSION "${_pass}")
endfunction()
if(NOT WIN32)
  region_counter_samehost_test(mixed_samehost mixed "${_arena};${_net}"
    mem=both)
  region_counter_samehost_test(mixed_samehost_alloc mixed "${_arena}" mem=alloc)
  region_counter_samehost_test(mixed_samehost_create mixed "${_net}")
  set_tests_properties(region_counter_mixed_mixed_samehost_alloc PROPERTIES
    FAIL_REGULAR_EXPRESSION "${_net}")
  set_tests_properties(region_counter_mixed_mixed_samehost_create PROPERTIES
    FAIL_REGULAR_EXPRESSION "through shared memory|through xpmem")
  region_counter_samehost_test(signal_samehost signal "${_shsig}")
  set_tests_properties(region_counter_mixed_signal_samehost PROPERTIES
    FAIL_REGULAR_EXPRESSION "travels in an active message")
  region_counter_samehost_test(get_samehost get
    "reads through shared memory \\(region arena\\)" mem=both)
  region_counter_samehost_test(nocounter_samehost nocounter
    "${_arena};${_net}" mem=both)
  region_counter_samehost_test(reuse_samehost reuse "${_arena};${_shsig}"
    mem=both)
  # The cases that had run only without +ipc. zero: zero-byte puts and a
  # zero-byte get through the arena, and the round fired through the
  # owner's fired list. detach_done: the teardown with detach callbacks
  # when the host peer's puts, with and without a counter, and its signals
  # go through shared memory, so that the notices report contributions that
  # landed in the peer's own thread; in error-checking builds also with the
  # registrations held and the completions delayed.
  region_counter_samehost_test(zero_samehost zero "${_arena}" mem=alloc)
  region_counter_samehost_test(detach_done_samehost detach_done
    "${_arena};${_shsig}" mem=alloc)
  if(RECONVERSE_REGION_CHECKS)
    region_counter_samehost_test(detach_done_delay_samehost detach_done
      "${_arena};${_shsig}" mem=alloc
      +region_test_registration_delay 50 +region_test_completion_delay 50)
  endif()
  # Owner-side contributions beside a host peer's signals through the
  # counter area; the landed counts with a host peer's puts, with and
  # without a counter, through the region arena and its signals through the
  # counter area, all counted where they land in the owner's area.
  region_counter_samehost_test(contribute_samehost contribute "${_shsig}")
  region_counter_samehost_test(landed_samehost landed "${_arena};${_shsig}"
    mem=alloc)
  # A counter migrated to the host peer: the other process's signals reach
  # the migrated counter through the host peer's counter area.
  region_counter_samehost_test(move_samehost move "${_shsig}")
  # A host peer's puts and gets through the region arena are complete when
  # the call returns: never in flight.
  region_counter_samehost_test(inflight_samehost inflight "${_arena}"
    mem=alloc)
  region_any_order(_pass "${_arena}"
    "inflight PASS: [^\n]*at most 0 puts and 0 gets")
  set_tests_properties(region_counter_mixed_inflight_samehost PROPERTIES
    PASS_REGULAR_EXPRESSION "${_pass}")
  # qd_remote from a host peer: its signals through the counter area count
  # nothing, its puts into the test's memory go through the network and
  # count as there (4), and with mem=alloc its puts through the arena count
  # nothing either (0).
  region_counter_samehost_test(qd_remote_samehost qd_remote "${_shsig}")
  region_counter_samehost_test(qd_remote_samehost_alloc qd_remote
    "${_arena};${_shsig}" mem=alloc)
  region_any_order(_pass "${_shsig}"
    "qd_remote PASS[^\n]*QD balanced at 4[^0-9]")
  set_tests_properties(region_counter_mixed_qd_remote_samehost PROPERTIES
    PASS_REGULAR_EXPRESSION "${_pass}")
  region_any_order(_pass "${_arena}" "${_shsig}"
    "qd_remote PASS[^\n]*QD balanced at 0[^0-9]")
  set_tests_properties(region_counter_mixed_qd_remote_samehost_alloc
    PROPERTIES PASS_REGULAR_EXPRESSION "${_pass}")
  # detach_stress through the arena: every cycle's attach maps its handle
  # to the arena and the counter area, and the handles come back for reuse
  # after 4096 detaches, which tests the reset of their same-host fields.
  add_test(NAME region_counter_mixed_detach_stress_samehost
    COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2 $<TARGET_FILE:region_counter_mixed>
            detach_stress +pe 8 +ipc +region_verbose ${_delay})
  region_any_order(_pass "${_arena}" "detach_stress PASS")
  set_tests_properties(region_counter_mixed_detach_stress_samehost PROPERTIES
    TIMEOUT 120 PASS_REGULAR_EXPRESSION "${_pass}")
  # An arena too small for the case's regions: CmiRegionAlloc gives
  # ordinary memory, the host peer's puts go through the network, and the
  # notice says so once, without +region_verbose.
  add_test(NAME region_counter_mixed_mixed_arena_full
    COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2 $<TARGET_FILE:region_counter_mixed>
            mixed mem=alloc +pe 4 +ipc +region_arena_bytes 65536)
  region_any_order(_pass "does not fit in the region arena" "mixed PASS")
  set_tests_properties(region_counter_mixed_mixed_arena_full PROPERTIES
    TIMEOUT 120 PASS_REGULAR_EXPRESSION "${_pass}")
  if(RECONVERSE_REGION_CHECKS)
    # A destroy while the round a host peer completed is still on the owner
    # PE's fired list: the owner's take of the list is held 1 s
    # (error-checking builds), and the destroy must withhold the counter's
    # index until the round's message has been handled.
    region_counter_samehost_test(withheld withheld "${_shsig}"
      +region_test_take_delay 1000)
  endif()
endif()

if(RECONVERSE_ENABLE_COMM_LCI2)
  # Two devices, ranks 0-1 of each process on device 0 and ranks 2-3 on
  # device 1: a one-sided transfer goes on the device its region was
  # registered on (#203). mixed with the owner on PE 0 (device 0), then
  # mixed and nocounter with the owner on the last PE (device 1), and get,
  # where every PE owns a region.
  add_test(NAME region_counter_mixed_2dev
    COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2 $<TARGET_FILE:region_counter_mixed>
            mixed +pe 8 +lci_ndevices 2 rounds=400)
  foreach(_case mixed nocounter get)
    add_test(NAME region_counter_mixed_2dev_${_case}_last
      COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2
              $<TARGET_FILE:region_counter_mixed> ${_case} +pe 8
              +lci_ndevices 2 owner=last rounds=400)
    set_tests_properties(region_counter_mixed_2dev_${_case}_last PROPERTIES
      TIMEOUT 120 PASS_REGULAR_EXPRESSION "${_case} PASS")
  endforeach()
  # Puts without a counter in messages where the backend has no put with
  # signal.
  add_test(NAME region_counter_mixed_nocounter_nosignal
    COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2 $<TARGET_FILE:region_counter_mixed>
            nocounter +pe 4 +lci_no_put_signal)
  set_tests_properties(region_counter_mixed_nocounter_nosignal PROPERTIES
    TIMEOUT 120 PASS_REGULAR_EXPRESSION "nocounter PASS")
  # The backend without put with signal: every put a message, gets one-sided.
  add_test(NAME region_counter_mixed_nosignal
    COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2 $<TARGET_FILE:region_counter_mixed>
            mixed +pe 4 +lci_no_put_signal +region_verbose)
  # The emulated put with signal (cxi's path): puts up to LCI's eager limit
  # as messages, larger ones as puts; then every put as a put; then every put
  # as a message.
  add_test(NAME region_counter_mixed_emulated
    COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2 $<TARGET_FILE:region_counter_mixed>
            mixed +pe 4 +lci_put_signal_emulate +region_verbose)
  add_test(NAME region_counter_mixed_emulated_puts
    COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2 $<TARGET_FILE:region_counter_mixed>
            mixed +pe 4 +lci_put_signal_emulate +put_message_max_bytes 0
            +region_verbose)
  add_test(NAME region_counter_mixed_emulated_messages
    COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2 $<TARGET_FILE:region_counter_mixed>
            mixed +pe 4 +lci_put_signal_emulate +put_message_max_bytes 65536
            +region_verbose)
  set_tests_properties(region_counter_mixed_2dev PROPERTIES TIMEOUT 120
    PASS_REGULAR_EXPRESSION "mixed PASS")
  set_tests_properties(region_counter_mixed_nosignal
    region_counter_mixed_emulated_messages PROPERTIES TIMEOUT 120
    PASS_REGULAR_EXPRESSION "in one message with its signal.*mixed PASS"
    FAIL_REGULAR_EXPRESSION "as a put with signal")
  set_tests_properties(region_counter_mixed_emulated_puts PROPERTIES
    TIMEOUT 120
    PASS_REGULAR_EXPRESSION "as a put with signal.*mixed PASS"
    FAIL_REGULAR_EXPRESSION "in one message with its signal")
  # both ways: the first rounds' puts, 8 to 4096 bytes, fit one eager
  # message (LCI's 8116 bytes at the default 8 KiB packet, less the 72-byte
  # header); the sixth's 8200 do not
  set_tests_properties(region_counter_mixed_emulated PROPERTIES TIMEOUT 120
    PASS_REGULAR_EXPRESSION
    "a 8-byte CmiPut to process 0 travels in one message with its signal.*a 8200-byte CmiPut to process 0 travels as a put with signal.*mixed PASS")
  # At the default threshold, emulated: a put of exactly the limit goes in
  # one eager message (header included), one of a byte more as a put with
  # signal.
  add_test(NAME region_counter_mixed_threshold
    COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2 $<TARGET_FILE:region_counter_mixed>
            threshold +pe 4 +lci_put_signal_emulate +region_verbose rounds=200)
  set_tests_properties(region_counter_mixed_threshold PROPERTIES TIMEOUT 120
    PASS_REGULAR_EXPRESSION
    "puts of ([0-9]+) and [0-9]+ bytes.*CmiPut to process 0 travels in one message with its signal \\([0-9]+ bytes, eager\\).*CmiPut to process 0 travels as a put with signal.*threshold PASS"
    FAIL_REGULAR_EXPRESSION "a 0-byte CmiPut|rendezvous")
  # The same with +ipc and a region of each kind: the threshold is the
  # network's, and the arena region's puts go through shared memory at
  # either size.
  if(NOT WIN32)
    region_counter_samehost_test(threshold_samehost threshold
      "${_arena};${_net}" mem=both
      +lci_put_signal_emulate rounds=200)
  endif()
endif()

if(RECONVERSE_ENABLE_COMM_LCW)
  # The LCW backend (+lcw_backend auto: LCW over LCI2 where LCW has it): no
  # one-sided transfers, so every put and get to another process is a
  # message, and CmiSignal is a Converse message, since LCW takes one
  # active-message handler. detach_done adds the owner's replies to the
  # notices, which are node-level Converse messages. contribute_destroy's
  # put is a message there too, and reuse_inflight's get a request and a
  # reply.
  foreach(_case mixed signal get nocounter qd_remote detach_done
          contribute_destroy reuse_inflight)
    add_test(NAME region_counter_mixed_lcw_${_case}
      COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2
              $<TARGET_FILE:region_counter_mixed> ${_case} +pe 4 +backend lcw
              +lcw_backend auto rounds=200)
    set_tests_properties(region_counter_mixed_lcw_${_case} PROPERTIES
      TIMEOUT 120 PASS_REGULAR_EXPRESSION "${_case} PASS")
  endforeach()
endif()

# Readiness errors that only the owner's process can see (design 11): the
# CTest entries match the abort, since the status is a signal. The launcher
# may be a CMake list (CI: "mpirun;--oversubscribe"); in a shell string its
# elements are joined with spaces.
list(JOIN RECONVERSE_TEST_LAUNCHER " " _region_launcher)
function(region_counter_early_test name pattern)
  add_test(NAME region_counter_early_${name}
    COMMAND sh -c "${_region_launcher} -n 2 $<TARGET_FILE:region_counter_mixed> ${name} +pe 2 2>&1; true")
  set_tests_properties(region_counter_early_${name} PROPERTIES
    PASS_REGULAR_EXPRESSION "${pattern}"
    FAIL_REGULAR_EXPRESSION "region_counter_mixed [a-z_]+ FAIL" TIMEOUT 60)
endfunction()
# The same with arguments, under its own name.
function(region_counter_early_args_test name case pattern)
  string(REPLACE ";" " " _args "${ARGN}")
  add_test(NAME region_counter_early_${name}
    COMMAND sh -c "${_region_launcher} -n 2 $<TARGET_FILE:region_counter_mixed> ${case} +pe 2 ${_args} 2>&1; true")
  set_tests_properties(region_counter_early_${name} PROPERTIES
    PASS_REGULAR_EXPRESSION "${pattern}"
    FAIL_REGULAR_EXPRESSION "region_counter_mixed [a-z_]+ FAIL" TIMEOUT 60)
endfunction()
if(NOT WIN32)
  # a signal through a target of a destroyed counter, from another process:
  # the origin's process refuses it once the detach request has run, and
  # the owner's process otherwise
  region_counter_early_test(stale_remote
    "the target is stale|destroyed this target's counter and detached this process")
  # the same from a host peer, which checks the line itself through the
  # shared counter area, in every build (only the check of a line, in this
  # process or through the area, prints this)
  region_counter_early_args_test(stale_peer stale_peer
    "CmiSignal: counter [0-9]+ \\(generation [0-9]+\\) of PE 0 was destroyed; this target is stale"
    +ipc)
  # an origin that keeps putting after the owner's CMI_DESTROY_DETACH_ALL;
  # refused in every build
  region_counter_early_test(detach_all_remote
    "CmiPut: the owner, PE 0, destroyed this target's region and detached this process")
  # the same from a host peer, whose puts copy into the region arena: its
  # transfers through shared memory are counted in flight, so the owner's
  # detach request either waits for one or makes it abort before the copy
  # (beginRemote). The verbose line goes to standard output and the abort
  # message to standard error, which the launcher relays separately, so
  # either can come first.
  region_any_order(_pass "${_arena}"
    "CmiPut: the owner, PE 0, destroyed this target's region and detached this process")
  region_counter_early_args_test(detach_all_peer detach_all_remote
    "${_pass}" +ipc +region_verbose)
  if(RECONVERSE_REGION_CHECKS)
    # a remote origin's second put before the owner re-armed
    region_counter_early_test(count_remote
      "a contribution arrived after the round fired and before the owner re-armed it")
    # the same from a host peer, into the region arena: the peer's own
    # decrement through the shared area finds the round fired (either line
    # first, as for detach_all_peer)
    region_any_order(_pass "${_arena}"
      "a contribution arrived after the round fired and before the owner re-armed it")
    region_counter_early_args_test(count_peer count_remote "${_pass}"
      mem=alloc +ipc +region_verbose)
  endif()
endif()

# CmiPut ping-pong from unregistered memory (open question 11): a short run
# here, so that it keeps building and running.
add_reconverse_executable(region_put_bench region_put_bench.cpp)
add_test(NAME region_put_bench
  COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2 $<TARGET_FILE:region_put_bench>
          fresh iters=5 max=262144 +pe 2)
set_tests_properties(region_put_bench PROPERTIES TIMEOUT 60
  PASS_REGULAR_EXPRESSION "262144 B: .*region_put_bench PASS")
# Source buffers whose addresses change: in turn from a few, and new pages
# every put.
add_test(NAME region_put_bench_rotate
  COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2 $<TARGET_FILE:region_put_bench>
          rotate count=4 iters=5 max=262144 +pe 2)
set_tests_properties(region_put_bench_rotate PROPERTIES TIMEOUT 60
  PASS_REGULAR_EXPRESSION "rotate4 262144 B: .*region_put_bench PASS")
if(NOT WIN32)
  add_test(NAME region_put_bench_mmap
    COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2 $<TARGET_FILE:region_put_bench>
            mmap iters=5 max=262144 +pe 2)
  set_tests_properties(region_put_bench_mmap PROPERTIES TIMEOUT 60
    PASS_REGULAR_EXPRESSION "mmap 262144 B: .*fill.*region_put_bench PASS")
  # The same-host ping-pong (development numbers only on this kind of run):
  # a CmiPut through the region arena, and the same bytes in a message
  # through the IPC pool. samehost: skip when the processes are on two hosts.
  add_test(NAME region_put_bench_samehost
    COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2 $<TARGET_FILE:region_put_bench>
            fixed iters=5 min=8 max=65536 factor=8 +pe 2 +ipc +region_verbose
            samehost)
  set_tests_properties(region_put_bench_samehost PROPERTIES TIMEOUT 60
    PASS_REGULAR_EXPRESSION
    "travels through shared memory \\(region arena\\).*65536 B: .*region_put_bench PASS")
  add_test(NAME region_put_bench_msg
    COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2 $<TARGET_FILE:region_put_bench>
            msg iters=5 min=8 max=65536 factor=8 +pe 2 +ipc samehost)
  set_tests_properties(region_put_bench_msg PROPERTIES TIMEOUT 60
    PASS_REGULAR_EXPRESSION "msg 65536 B: .*region_put_bench PASS")
  # A CmiSignal-only round trip: a host peer's decrement of the owner's
  # counter in shared memory, and its firing through the fired list.
  add_test(NAME region_put_bench_signal
    COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2 $<TARGET_FILE:region_put_bench>
            signal iters=5 min=8 max=8 +pe 2 +ipc samehost)
  set_tests_properties(region_put_bench_signal PROPERTIES TIMEOUT 60
    PASS_REGULAR_EXPRESSION "signal 8 B: .*region_put_bench PASS")
endif()

# The network refuses to register the regions' host memory (error-checking
# builds, +region_test_refuse_region_reg, which refuses only CmiRegionCreate's
# registration): the regions publish no remote key, so puts from the other
# process travel as messages (up to 64 KiB, which would otherwise be puts
# with signal: none is), and gets as requests and replies; one notice per
# process.
if(RECONVERSE_REGION_CHECKS AND RECONVERSE_ENABLE_COMM_LCI2)
  set(_host_refused "CmiRegionCreate on PE [0-9]+: the network refused to register host memory at [0-9a-fx]+ \\([0-9]+ bytes\\): -+ refused for a test \\(setTestRegistrationRefuser\\). puts and gets from other processes to this region travel as messages")
  add_test(NAME region_counter_mixed_mixed_refuse_region_2proc
    COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2 $<TARGET_FILE:region_counter_mixed>
            mixed +pe 4 +region_verbose +region_test_refuse_region_reg 0)
  region_any_order(_pass "${_host_refused}"
    "a [0-9]+-byte CmiPut to process 0 travels in one message with its signal"
    "mixed PASS")
  set_tests_properties(region_counter_mixed_mixed_refuse_region_2proc
    PROPERTIES TIMEOUT 120 PASS_REGULAR_EXPRESSION "${_pass}"
    FAIL_REGULAR_EXPRESSION "travels as a put with signal")
  add_test(NAME region_counter_mixed_get_refuse_region_2proc
    COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2 $<TARGET_FILE:region_counter_mixed>
            get +pe 4 +region_test_refuse_region_reg -1)
  region_any_order(_pass "${_host_refused}" "get PASS")
  set_tests_properties(region_counter_mixed_get_refuse_region_2proc
    PROPERTIES TIMEOUT 120 PASS_REGULAR_EXPRESSION "${_pass}")
endif()

# A region_counter_mixed case run with +ipc, and a region_put_bench run with
# +ipc and samehost, skip themselves when the processes are not all on one
# host.
get_property(_region_tests DIRECTORY PROPERTY TESTS)
set_tests_properties(${_region_tests} PROPERTIES
  SKIP_REGULAR_EXPRESSION "region_(counter_mixed|put_bench) [a-z0-9_]+ SKIP")

# The skip itself: +skip_cpu_topology makes each process a host of its own.
# Registered after the property above, so that it passes on the SKIP line.
add_test(NAME region_counter_mixed_ipc_otherhost
  COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2 $<TARGET_FILE:region_counter_mixed>
          mixed +pe 4 +ipc +skip_cpu_topology)
set_tests_properties(region_counter_mixed_ipc_otherhost PROPERTIES TIMEOUT 120
  PASS_REGULAR_EXPRESSION "region_counter_mixed mixed SKIP"
  FAIL_REGULAR_EXPRESSION "PASS")
if(NOT WIN32)
  add_test(NAME region_put_bench_samehost_otherhost
    COMMAND ${RECONVERSE_TEST_LAUNCHER} -n 2 $<TARGET_FILE:region_put_bench>
            fixed iters=5 min=8 max=8 +pe 2 +ipc samehost +skip_cpu_topology)
  set_tests_properties(region_put_bench_samehost_otherhost PROPERTIES
    TIMEOUT 60 PASS_REGULAR_EXPRESSION "region_put_bench fixed SKIP"
    FAIL_REGULAR_EXPRESSION "PASS|passed")
endif()
