# The glibc malloc tuning: the startup line, and the mmap threshold in effect
# (the program's -expect). Only on glibc without jemalloc.
include(CheckCXXSourceCompiles)
check_cxx_source_compiles("#include <cstdlib>
#ifndef __GLIBC__
#error not glibc
#endif
int main() { return 0; }" RECONVERSE_TESTS_GLIBC)

if(RECONVERSE_TESTS_GLIBC AND NOT RECONVERSE_USE_JEMALLOC)
  add_reconverse_executable(glibc_malloc_tuning glibc_malloc_tuning.cpp)
  set(_tuned "Reconverse> glibc malloc tuned: mmap threshold 32 MB, trim threshold 32 MB, top pad 32 MB \\(")
  set(_pass "glibc_malloc_tuning: 16 MB block from [a-z]+: PASS")

  # name | expected block | environment | options ...
  function(_gmt name expect env)
    add_test(NAME glibc_malloc_tuning-${name}
             COMMAND glibc_malloc_tuning -expect ${expect} ${ARGN})
    set_tests_properties(glibc_malloc_tuning-${name} PROPERTIES TIMEOUT 60)
    if(env)
      set_tests_properties(glibc_malloc_tuning-${name} PROPERTIES ENVIRONMENT "${env}")
    endif()
  endfunction()

  # On by default with 8 PEs per process, from any of +p, +ppn and +pe.
  foreach(opt p ppn pe)
    _gmt(${opt}8 heap "" +${opt} 8)
    set_tests_properties(glibc_malloc_tuning-${opt}8 PROPERTIES
      PASS_REGULAR_EXPRESSION "${_tuned}.*${_pass}")
  endforeach()
  # Off below 8 PEs, with the off flag (and its other spelling), and silent under ++quiet.
  _gmt(p4 mmap "" +p 4)
  _gmt(off mmap "" +p 8 +noglibc_tuned_malloc)
  _gmt(off-alias mmap "" +p 8 +no_glibc_tuned_malloc)
  _gmt(quiet heap "" +p 8 ++quiet)
  foreach(t p4 off off-alias quiet)
    set_tests_properties(glibc_malloc_tuning-${t} PROPERTIES
      PASS_REGULAR_EXPRESSION "${_pass}" FAIL_REGULAR_EXPRESSION "glibc malloc")
  endforeach()
  # On for any process with +glibc_tuned_malloc.
  _gmt(on heap "" +p 2 +glibc_tuned_malloc)
  set_tests_properties(glibc_malloc_tuning-on PROPERTIES
    PASS_REGULAR_EXPRESSION "${_tuned}.*${_pass}")
  # A setting from the environment is kept, in either spelling, and the others
  # are tuned. With the mmap threshold of the environment (128 KB) and a top
  # pad of 0, the block is mmapped; had the tuning set the threshold, it would
  # come from the heap.
  _gmt(env-mmap mmap "MALLOC_MMAP_THRESHOLD_=131072;MALLOC_TOP_PAD_=0" +p 8)
  _gmt(tunables-mmap mmap "GLIBC_TUNABLES=glibc.malloc.tcache_count=7:glibc.malloc.mmap_threshold=131072:glibc.malloc.top_pad=0" +p 8)
  foreach(t env-mmap tunables-mmap)
    set_tests_properties(glibc_malloc_tuning-${t} PROPERTIES
      PASS_REGULAR_EXPRESSION "glibc malloc tuned: trim threshold 32 MB; from the environment: mmap threshold, top pad \\(.*${_pass}")
  endforeach()
  _gmt(env-trim heap "MALLOC_TRIM_THRESHOLD_=131072" +p 8)
  set_tests_properties(glibc_malloc_tuning-env-trim PROPERTIES
    PASS_REGULAR_EXPRESSION "glibc malloc tuned: mmap threshold 32 MB, top pad 32 MB; from the environment: trim threshold \\(.*${_pass}")
  # Another malloc tunable leaves the tuning on.
  _gmt(tunables-other heap "GLIBC_TUNABLES=glibc.malloc.tcache_count=7" +p 8)
  set_tests_properties(glibc_malloc_tuning-tunables-other PROPERTIES
    PASS_REGULAR_EXPRESSION "${_tuned}.*${_pass}")
  # All three from the environment: nothing tuned.
  _gmt(tunables-all mmap "GLIBC_TUNABLES=glibc.malloc.mmap_threshold=131072:glibc.malloc.trim_threshold=131072:glibc.malloc.top_pad=0" +p 8)
  set_tests_properties(glibc_malloc_tuning-tunables-all PROPERTIES
    PASS_REGULAR_EXPRESSION "glibc malloc: mmap threshold, trim threshold, top pad from the environment; not tuned.*${_pass}")
endif()
