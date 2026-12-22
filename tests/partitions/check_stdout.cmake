# Runs the partitions test with +stdout and checks where its output went:
#   1. +partitions 2, two processes each, +stdout <dir>/rep%d/out.log: one file
#      per partition, holding the lines of both of its processes and nothing
#      from the other partition; the launcher's stdout keeps only what was
#      printed before the redirection. A second run appends to the files.
#   2. one partition, +stdout <dir>/single (no %d): the file is single.0.
#   3. a format with a non-integer conversion is rejected before any file is
#      opened.
# Expects -DEXE and -DOUTDIR, and the test launcher with its arguments after --:
#   cmake -DEXE=... -DOUTDIR=... -P check_stdout.cmake -- mpirun --oversubscribe
set(launcher "")
set(after_dashes FALSE)
math(EXPR last "${CMAKE_ARGC} - 1")
foreach(i RANGE ${last})
  if(after_dashes)
    list(APPEND launcher "${CMAKE_ARGV${i}}")
  elseif("${CMAKE_ARGV${i}}" STREQUAL "--")
    set(after_dashes TRUE)
  endif()
endforeach()
if(NOT launcher)
  message(FATAL_ERROR "no test launcher given after --")
endif()

function(run_partitions)
  execute_process(COMMAND ${launcher} ${ARGN}
                  RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
  set(rc "${rc}" PARENT_SCOPE)
  set(out "${out}" PARENT_SCOPE)
  set(err "${err}" PARENT_SCOPE)
endfunction()

function(expect_count file text count)
  file(READ "${file}" content)
  string(REGEX MATCHALL "${text}" hits "${content}")
  list(LENGTH hits n)
  if(NOT n EQUAL count)
    message(FATAL_ERROR "${file}: '${text}' appears ${n} times, expected ${count}:\n${content}")
  endif()
endfunction()

file(REMOVE_RECURSE "${OUTDIR}")
file(MAKE_DIRECTORY "${OUTDIR}/rep0" "${OUTDIR}/rep1")

# 1. two partitions, run twice
foreach(round 1 2)
  run_partitions(-n 4 ${EXE} +pe 8 +partitions 2 -expect-partitions 2
                 +stdout ${OUTDIR}/rep%d/out.log)
  if(NOT rc EQUAL 0)
    message(FATAL_ERROR "two partitions, round ${round}: exit ${rc}\n${out}\n${err}")
  endif()
  string(FIND "${out}" "Redirecting stdout to files ${OUTDIR}/rep0/out.log through 1" at)
  if(at EQUAL -1)
    message(FATAL_ERROR "no redirection notice on the launcher's stdout:\n${out}")
  endif()
  string(FIND "${out}" "Partition test:" at)
  if(NOT at EQUAL -1)
    message(FATAL_ERROR "application output left on the launcher's stdout:\n${out}")
  endif()
endforeach()
foreach(p 0 1)
  set(f "${OUTDIR}/rep${p}/out.log")
  math(EXPR other "1 - ${p}")
  foreach(proc 0 1)
    expect_count("${f}" "Partition ${p} of 2: process ${proc} " 2)
    expect_count("${f}" "Partition ${other} of 2: process ${proc} " 0)
  endforeach()
endforeach()
expect_count("${OUTDIR}/rep0/out.log" "Partition test: 2 partitions" 2)
expect_count("${OUTDIR}/rep1/out.log" "Partition test:" 0)

# 2. one partition, no %d in the name
run_partitions(-n 2 ${EXE} +pe 4 -expect-partitions 1 +stdout ${OUTDIR}/single)
if(NOT rc EQUAL 0)
  message(FATAL_ERROR "one partition: exit ${rc}\n${out}\n${err}")
endif()
expect_count("${OUTDIR}/single.0" "Partition 0 of 1: process [01] " 2)

# 3. a %s in the name
run_partitions(-n 2 ${EXE} +pe 4 +partitions 2 +stdout ${OUTDIR}/bad%s)
if(rc EQUAL 0)
  message(FATAL_ERROR "+stdout with %s was accepted:\n${out}\n${err}")
endif()
string(FIND "${err}" "may contain up to three integer conversions" at)
if(at EQUAL -1)
  message(FATAL_ERROR "+stdout with %s: no explanation on stderr:\n${err}")
endif()
file(GLOB stray "${OUTDIR}/bad*")
if(stray)
  message(FATAL_ERROR "+stdout with %s created ${stray}")
endif()

# 4. ++quiet: the redirection still happens, without the notice
run_partitions(-n 2 ${EXE} +pe 4 +partitions 2 ++quiet +stdout ${OUTDIR}/quiet%d)
if(NOT rc EQUAL 0)
  message(FATAL_ERROR "++quiet: exit ${rc}\n${out}\n${err}")
endif()
string(FIND "${out}" "Redirecting stdout" at)
if(NOT at EQUAL -1)
  message(FATAL_ERROR "++quiet: the redirection notice was printed:\n${out}")
endif()
if(NOT EXISTS "${OUTDIR}/quiet0" OR NOT EXISTS "${OUTDIR}/quiet1")
  message(FATAL_ERROR "++quiet: the per-partition files were not created")
endif()
