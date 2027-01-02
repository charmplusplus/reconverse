if(RECONVERSE_TRY_ENABLE_COMM_LCI2)
  # Which LCI reconverse builds against (README.md, "Which LCI is used"):
  #
  #  1. FETCHCONTENT_SOURCE_DIR_LCI set: that LCI source tree, built here.
  #  2. An installed LCI the user names with LCI_DIR or LCI_ROOT (CMake
  #     variable or environment): only those locations are searched, and an
  #     unusable or missing LCI there is an error.
  #  3. An installed LCI under the CMake variable CMAKE_PREFIX_PATH (-D on the
  #     cmake line, not the environment variable, which module systems set
  #     for unrelated packages): only those prefixes are searched.
  #  4. Otherwise, with RECONVERSE_AUTOFETCH_LCI2=ON (the default), the
  #     pinned commit RECONVERSE_AUTOFETCH_LCI2_TAG is fetched and built.
  #     With it OFF, CMake's default search for an installed LCI, which
  #     includes the system prefixes and <prefix>/lci*, as before.
  #
  # CMake's default search is used only when the fetch is turned off: it
  # takes any LCI in /usr/local, /opt/lci* or a prefix on PATH, and a Charm++
  # build once linked an LCI from another branch that way, with nothing at
  # configure time saying so.

  # find_package caches LCI_DIR. Forget a value that this file's own search
  # left, so that changing or removing LCI_ROOT or CMAKE_PREFIX_PATH takes
  # effect when an existing build directory is reconfigured. An LCI_DIR the
  # user passed differs from it and is kept.
  if(LCI_DIR AND "${LCI_DIR}" STREQUAL "${_RECONVERSE_LCI_DIR_SEARCHED}")
    unset(LCI_DIR CACHE)
  endif()
  set(_lci_dir_from_user "${LCI_DIR}")

  # Sets _lci_problem to "" if the LCI that find_package just looked for is
  # usable, and otherwise to the reason it is not.
  macro(_reconverse_lci_check)
    if(NOT _lci_dir_from_user)
      set(_RECONVERSE_LCI_DIR_SEARCHED "${LCI_DIR}"
          CACHE INTERNAL "LCI_DIR as reconverse's own search left it")
    endif()
    if(NOT LCI_FOUND)
      set(_lci_problem "no LCI installation was found")
    elseif(LCI_WITH_LCT_ONLY)
      set(_lci_problem "the LCI at ${LCI_DIR} is only LCT")
    elseif(LCI_VERSION VERSION_LESS 2.0.0)
      set(_lci_problem "the LCI at ${LCI_DIR} is LCIv1 (${LCI_VERSION})")
    else()
      set(_lci_problem "")
    endif()
  endmacro()

  set(_lci_named_by "")
  if(LCI_DIR)
    list(APPEND _lci_named_by "LCI_DIR=${LCI_DIR}")
  endif()
  if(LCI_ROOT)
    list(APPEND _lci_named_by "LCI_ROOT=${LCI_ROOT}")
  endif()
  if(DEFINED ENV{LCI_DIR} AND NOT "$ENV{LCI_DIR}" STREQUAL "")
    list(APPEND _lci_named_by "LCI_DIR=$ENV{LCI_DIR} (environment)")
  endif()
  if(DEFINED ENV{LCI_ROOT} AND NOT "$ENV{LCI_ROOT}" STREQUAL "")
    list(APPEND _lci_named_by "LCI_ROOT=$ENV{LCI_ROOT} (environment)")
  endif()
  string(REPLACE ";" ", " _lci_named_by_text "${_lci_named_by}")

  set(_lci_source "") # checkout, fetched or installed
  set(_lci_no_backend "")
  if(FETCHCONTENT_SOURCE_DIR_LCI)
    set(_lci_source checkout)
    if(_lci_named_by)
      message(STATUS "LCI: FETCHCONTENT_SOURCE_DIR_LCI is set, so "
                     "${_lci_named_by_text} is not used")
    endif()
  elseif(_lci_named_by)
    # First the standard layout, <prefix>/lib/cmake/LCI, which makes LCI_DIR
    # that directory (Charm++ finds lcrun from it); then LCIConfig.cmake
    # directly in <prefix>/lib/cmake or lib64/cmake, where earlier LCI
    # releases put it.
    set(_lci_roots ${LCI_ROOT} $ENV{LCI_ROOT} $ENV{LCI_DIR})
    find_package(LCI CONFIG QUIET NO_DEFAULT_PATH PATHS ${_lci_roots})
    if(NOT LCI_FOUND)
      find_package(LCI CONFIG NO_DEFAULT_PATH PATHS ${_lci_roots}
                   PATH_SUFFIXES lib/cmake lib64/cmake)
    endif()
    _reconverse_lci_check()
    if(_lci_problem)
      message(FATAL_ERROR
        "LCI: ${_lci_named_by_text} says where LCI is installed, but "
        "${_lci_problem} there. Point LCI_ROOT (the install prefix) or LCI_DIR (the "
        "directory holding LCIConfig.cmake) at an LCI 2 installation, or unset "
        "both to build the pinned LCI (commit ${RECONVERSE_AUTOFETCH_LCI2_TAG}).")
    endif()
    set(_lci_source installed)
    set(_lci_how "named by ${_lci_named_by_text}")
  elseif(CMAKE_PREFIX_PATH)
    find_package(LCI CONFIG QUIET NO_DEFAULT_PATH PATHS ${CMAKE_PREFIX_PATH})
    _reconverse_lci_check()
    if(NOT _lci_problem)
      set(_lci_source installed)
      set(_lci_how "found under CMAKE_PREFIX_PATH")
    elseif(LCI_FOUND)
      message(STATUS "LCI: not using the LCI under CMAKE_PREFIX_PATH: "
                     "${_lci_problem}")
    endif()
  endif()

  # RECONVERSE_LCI_PORTABLE's cache values for an LCI built here (README.md,
  # "Portable LCI build"). Turning the option on sets those still at LCI's
  # default; turning it off removes those still at the option's value.
  if(_lci_source STREQUAL "checkout"
     OR (NOT _lci_source AND RECONVERSE_AUTOFETCH_LCI2))
    set(_lci_portable_turned_on OFF)
    get_property(_lct_configured CACHE LCT_PMI_BACKEND_ENABLE_PMI2
                 PROPERTY VALUE SET)
    if(RECONVERSE_LCI_PORTABLE AND NOT _RECONVERSE_LCI_PORTABLE_WAS
       AND (DEFINED _RECONVERSE_LCI_PORTABLE_WAS OR _lct_configured))
      set(_lci_portable_turned_on ON)
    endif()
    macro(_reconverse_lci_portable_value var type value lci_default doc)
      if(RECONVERSE_LCI_PORTABLE)
        if(_lci_portable_turned_on AND "${${var}}" STREQUAL "${lci_default}")
          set(${var} "${value}" CACHE ${type} "${doc}" FORCE)
        else()
          set(${var} "${value}" CACHE ${type} "${doc}")
        endif()
      elseif(_RECONVERSE_LCI_PORTABLE_WAS AND "${${var}}" STREQUAL "${value}")
        unset(${var} CACHE)
      endif()
    endmacro()
    _reconverse_lci_portable_value(LCI_USE_TCMALLOC BOOL OFF ON
                                   "Use TCMalloc for memory allocation")
    _reconverse_lci_portable_value(LCI_NETWORK_BACKENDS STRING ofi "ibv;ofi"
                                   "Network backends to build.")
    set(_RECONVERSE_LCI_PORTABLE_WAS ${RECONVERSE_LCI_PORTABLE}
        CACHE INTERNAL "RECONVERSE_LCI_PORTABLE at the last configure")
  endif()

  if(NOT _lci_source)
    if(RECONVERSE_AUTOFETCH_LCI2)
      set(_lci_source fetched)
      # LCI's configure stops with an error when it finds neither libibverbs
      # nor libfabric. Look for them as LCI's FindIBV and FindOFI do (same
      # cache variables) and leave LCI out without either, or without
      # libfabric for RECONVERSE_LCI_PORTABLE. A user-set
      # LCI_NETWORK_BACKENDS is left to LCI.
      if(NOT DEFINED LCI_NETWORK_BACKENDS
         OR (RECONVERSE_LCI_PORTABLE AND LCI_NETWORK_BACKENDS STREQUAL "ofi"))
        find_package(PkgConfig QUIET)
        if(PKG_CONFIG_FOUND)
          pkg_check_modules(_IBV_PC QUIET libibverbs)
          pkg_check_modules(_OFI_PC QUIET libfabric)
        endif()
        find_path(IBV_INCLUDE_DIR NAMES "infiniband/verbs.h"
                  PATHS ${_IBV_PC_INCLUDE_DIRS}
                  HINTS $ENV{IBV_ROOT} $ENV{LIBIBVERBS_ROOT}
                  PATH_SUFFIXES include)
        find_library(IBV_LIBRARY NAMES ibverbs
                     PATHS ${_IBV_PC_LIBRARY_DIRS}
                     HINTS $ENV{IBV_ROOT} $ENV{LIBIBVERBS_ROOT}
                     PATH_SUFFIXES lib)
        find_path(OFI_INCLUDE_DIR NAMES "rdma/fabric.h"
                  PATHS ${_OFI_PC_INCLUDE_DIRS}
                  HINTS $ENV{OFI_ROOT} $ENV{LIBFABRIC_ROOT}
                  PATH_SUFFIXES include)
        find_library(OFI_LIBRARY NAMES fabric
                     PATHS ${_OFI_PC_LIBRARY_DIRS}
                     HINTS $ENV{OFI_ROOT} $ENV{LIBFABRIC_ROOT}
                     PATH_SUFFIXES lib)
        if(RECONVERSE_LCI_PORTABLE)
          if(NOT (OFI_INCLUDE_DIR AND OFI_LIBRARY))
            set(_lci_source "")
            set(_lci_no_backend "RECONVERSE_LCI_PORTABLE builds LCI over libfabric, and libfabric was not found (set OFI_ROOT, or OFI_INCLUDE_DIR and OFI_LIBRARY).")
          endif()
        elseif(NOT (IBV_INCLUDE_DIR AND IBV_LIBRARY)
               AND NOT (OFI_INCLUDE_DIR AND OFI_LIBRARY))
          set(_lci_source "")
          set(_lci_no_backend "LCI needs libibverbs or libfabric, and neither was found.")
        endif()
      endif()
    else()
      # The fetch is turned off: look for an installed LCI wherever CMake
      # looks by default.
      find_package(LCI CONFIG)
      _reconverse_lci_check()
      if(_lci_problem)
        message(STATUS "LCI: RECONVERSE_AUTOFETCH_LCI2 is OFF and "
                       "CMake's default search found no usable LCI: "
                       "${_lci_problem}")
      else()
        set(_lci_source installed)
        set(_lci_how
            "found by CMake's default search: RECONVERSE_AUTOFETCH_LCI2 is OFF")
      endif()
    endif()
  endif()

  if(_lci_source STREQUAL "installed")
    if(RECONVERSE_LCI_PORTABLE)
      message(WARNING "LCI: RECONVERSE_LCI_PORTABLE applies to an LCI built "
                      "here; the installed LCI at ${LCI_DIR} is used as it was built.")
    endif()
    # LCI's config gives LCI_VERSION (2.0.0); its installed lci_config.hpp
    # also has LCI_VERSION_FULL, which ends in the short hash of the commit
    # it was configured from.
    set(_lci_version "${LCI_VERSION}")
    set(_lci_hash "")
    foreach(_dir IN LISTS LCI_INCLUDE_DIRS)
      if(EXISTS "${_dir}/lci_config.hpp")
        file(STRINGS "${_dir}/lci_config.hpp" _lci_full_line
             REGEX "^#define LCI_VERSION_FULL ")
        if(_lci_full_line MATCHES "\"([^\"]*)\"")
          set(_lci_version "${CMAKE_MATCH_1}")
          if(_lci_version MATCHES "-([0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f]+)$")
            set(_lci_hash "${CMAKE_MATCH_1}")
          endif()
        endif()
        break()
      endif()
    endforeach()
    set(_lci_pinned OFF)
    if(_lci_hash)
      string(FIND "${RECONVERSE_AUTOFETCH_LCI2_TAG}" "${_lci_hash}" _pos)
      if(_pos EQUAL 0)
        set(_lci_pinned ON)
      endif()
    endif()
    if(_lci_pinned)
      message(STATUS "LCI: ${LCI_DIR}, LCI ${_lci_version}, installed "
                     "(${_lci_how}), built from the pinned commit "
                     "${RECONVERSE_AUTOFETCH_LCI2_TAG}")
    else()
      message(STATUS "LCI: ${LCI_DIR}, LCI ${_lci_version}, installed "
                     "(${_lci_how}), not the pinned commit "
                     "${RECONVERSE_AUTOFETCH_LCI2_TAG}")
      message(WARNING
        "LCI: building against an installed LCI (${LCI_DIR}, LCI "
        "${_lci_version}) that is not the commit this reconverse pins "
        "(${RECONVERSE_AUTOFETCH_LCI2_TAG}). That combination is untested "
        "with this reconverse. To use the pinned LCI instead, unset LCI_ROOT "
        "and LCI_DIR, keep the LCI prefix out of CMAKE_PREFIX_PATH, and leave "
        "RECONVERSE_AUTOFETCH_LCI2 ON.")
    endif()
    set(RECONVERSE_ENABLE_COMM_LCI2 ON)
  elseif(_lci_source)
    include(FetchContent)
    if(RECONVERSE_ENABLE_CUDA)
      set(LCI_USE_CUDA ON CACHE BOOL "Enable CUDA support in LCI" FORCE)
    endif()
    if(RECONVERSE_ENABLE_HIP)
      set(LCI_USE_HIP ON CACHE BOOL "Enable HIP support in LCI" FORCE)
    endif()
    # Compile in LCI's registration cache (LCI cannot build it on Apple).
    # At run time it is on for ibv, where repeated sends of long-lived buffers
    # hit it instead of re-registering, and off on OFI, where libfabric caches
    # registrations itself (see CommBackendLCI::init).
    # LCI_ATTR_USE_REG_CACHE overrides either default.
    if(NOT APPLE)
      set(LCI_USE_REG_CACHE ON CACHE BOOL
          "Enable LCI's memory registration cache" FORCE)
    endif()
    # LCI defaults to -march=native when the compiler takes it (the library
    # then needs the build host's CPU). That is not wanted in a Charm++ build
    # that is installed or copied to other machines, so default it off here.
    # A -DLCI_OPTIMIZE_FOR_NATIVE=ON given to CMake is already in the cache
    # and is kept.
    set(LCI_OPTIMIZE_FOR_NATIVE OFF CACHE BOOL "Build with -march=native")
    # RECONVERSE_LCI_PORTABLE: LCT's own PMI-1/PMI-2 clients, unless a -D
    # sets one of these variables.
    if(RECONVERSE_LCI_PORTABLE)
      foreach(_pkg PMI PMI2 PMIx)
        get_property(_user_set CACHE CMAKE_DISABLE_FIND_PACKAGE_${_pkg}
                     PROPERTY VALUE SET)
        if(NOT _user_set)
          set(CMAKE_DISABLE_FIND_PACKAGE_${_pkg} ON)
        endif()
      endforeach()
    endif()
    # LCT caches LCT_PMI_BACKEND_ENABLE_PMIX from its first PMIx search: off
    # while that search is off, and searched for again once it is back on.
    if(CMAKE_DISABLE_FIND_PACKAGE_PMIx)
      set(LCT_PMI_BACKEND_ENABLE_PMIX OFF CACHE BOOL
          "Enable PMIx as the process management backend" FORCE)
      set(_RECONVERSE_LCI_PMIX_OFF ON CACHE INTERNAL "")
    elseif(_RECONVERSE_LCI_PMIX_OFF)
      unset(LCT_PMI_BACKEND_ENABLE_PMIX CACHE)
      set(_RECONVERSE_LCI_PMIX_OFF OFF CACHE INTERNAL "")
    endif()
    FetchContent_Declare(
      lci
      GIT_REPOSITORY ${RECONVERSE_LCI2_REPOSITORY}
      GIT_TAG ${RECONVERSE_AUTOFETCH_LCI2_TAG})
    FetchContent_MakeAvailable(lci)
    # LCI vendors a UCX snapshot whose ucs/sys/stubs.h declares
    #   void ucs_empty_function();
    # with an empty parameter list. Through C17 that means "unspecified
    # parameters", so ucs/async/async.c is free to initialise typed function
    # pointers with it. C23 redefines () as (void), which makes those
    # initialisers incompatible-pointer errors -- and GCC 15 compiles as
    # -std=gnu23 by default. That is the whole reason this snapshot builds
    # under GCC 14 and breaks under GCC 15 (charmplusplus/reconverse#247);
    # it is not an arm, CUDA or optimisation-level effect, though #247 was
    # first seen through an arm CUDA build.
    # The snapshot is pre-C23 C, so pin it to the standard it was written
    # against rather than silencing the diagnostic: -Wno-incompatible-pointer-types
    # would hide real mismatches in the same target, and patching the vendored
    # source would be overwritten by the next LCI bump.
    if(TARGET lci-ucx)
      set_property(TARGET lci-ucx PROPERTY C_STANDARD 17)
    endif()
    set(LCI_VERSION ${LCI_VERSION} PARENT_SCOPE)
    set(RECONVERSE_ENABLE_COMM_LCI2 ON)
    if(_lci_source STREQUAL "fetched")
      message(STATUS "LCI: ${lci_SOURCE_DIR}, LCI ${LCI_VERSION}, fetched at "
                     "${RECONVERSE_AUTOFETCH_LCI2_TAG}")
    else()
      # LCI's own LCI_VERSION_FULL hashes the top-level source tree, not
      # LCI's, when LCI is built inside another project; ask git directly.
      set(_lci_commit "")
      find_package(Git QUIET)
      if(GIT_FOUND)
        execute_process(
          COMMAND "${GIT_EXECUTABLE}" rev-parse HEAD
          WORKING_DIRECTORY "${FETCHCONTENT_SOURCE_DIR_LCI}"
          OUTPUT_VARIABLE _lci_commit
          OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
      endif()
      if(NOT _lci_commit)
        set(_lci_pin_text "commit unknown, pinned commit ${RECONVERSE_AUTOFETCH_LCI2_TAG}")
      elseif(_lci_commit STREQUAL RECONVERSE_AUTOFETCH_LCI2_TAG)
        set(_lci_pin_text "at the pinned commit ${_lci_commit}")
      else()
        set(_lci_pin_text "at ${_lci_commit}, not the pinned commit ${RECONVERSE_AUTOFETCH_LCI2_TAG}")
      endif()
      message(STATUS "LCI: ${FETCHCONTENT_SOURCE_DIR_LCI}, LCI ${LCI_VERSION}, "
                     "local source tree (FETCHCONTENT_SOURCE_DIR_LCI), ${_lci_pin_text}")
    endif()
  endif()

  if(RECONVERSE_ENABLE_COMM_LCI2)
    # LCI is a private dependency of reconverse
    # but we need to link it publicly in case reconverse is built as a static library.
    # LCI::lct too: comm_backend_lci.cpp calls LCT functions (LCT_pmi_abort), and an
    # installed LCI's LCI::lci target does not link liblct.
    target_link_libraries(reconverse PUBLIC LCI::lci LCI::lct)
    target_sources(reconverse PRIVATE comm_backend_lci.cpp)
    # AllocatorLCI gives LCI the message pool's registration for a rendezvous
    # AM's receive buffer through allocator_base_t::allocate_with_mr, which LCI
    # added in 6f0cda12 (uiuc-hpc/lci#226). An installed LCI may be older, and
    # LCI has no version or macro that says so, so try compiling an override.
    # Without the hook the override is left out, and LCI registers each such
    # buffer itself, as before. A fetched LCI is the pinned tag, which has it;
    # its target is not built yet, so it could not be tried anyway.
    get_target_property(_reconverse_lci_imported LCI::lci IMPORTED)
    if(_reconverse_lci_imported)
      include(CheckCXXSourceCompiles)
      set(CMAKE_REQUIRED_LIBRARIES LCI::lci LCI::lct)
      check_cxx_source_compiles("
        #include \"lci.hpp\"
        struct A : lci::allocator_base_t {
          void *allocate(size_t) override { return nullptr; }
          void deallocate(void *) override {}
          void *allocate_with_mr(size_t, lci::device_t, lci::mr_t *) override {
            return nullptr;
          }
        };
        int main() { A a; return a.allocate(0) != nullptr; }"
        RECONVERSE_LCI_ALLOCATE_WITH_MR)
      unset(CMAKE_REQUIRED_LIBRARIES)
      if(NOT RECONVERSE_LCI_ALLOCATE_WITH_MR)
        message(
          STATUS
            "The installed LCI has no allocator_base_t::allocate_with_mr (LCI 6f0cda12 and later): LCI registers every rendezvous AM receive buffer itself"
        )
      endif()
    else()
      set(RECONVERSE_LCI_ALLOCATE_WITH_MR ON)
    endif()
    if(RECONVERSE_LCI_ALLOCATE_WITH_MR)
      target_compile_definitions(reconverse PRIVATE RECONVERSE_LCI_ALLOCATE_WITH_MR=1)
    endif()
    # Whether this LCI can change the set of processes (RECONVERSE_SHRINK_EXPAND).
    # LCI has no version or macro that says so: look for the function in its
    # header, which is there before a fetched LCI is built.
    set(RECONVERSE_LCI_RECONFIGURE OFF)
    foreach(_dir IN LISTS LCI_INCLUDE_DIRS ITEMS "${lci_SOURCE_DIR}/src/api")
      if(EXISTS "${_dir}/lci.hpp")
        file(STRINGS "${_dir}/lci.hpp" _lci_reconfigure
             REGEX "^bool supports_reconfigure_peers\\(")
        if(_lci_reconfigure)
          set(RECONVERSE_LCI_RECONFIGURE ON)
        endif()
        break()
      endif()
    endforeach()
    if(RECONVERSE_LCI_RECONFIGURE)
      target_compile_definitions(reconverse PRIVATE RECONVERSE_LCI_RECONFIGURE=1)
    elseif(RECONVERSE_SHRINK_EXPAND)
      message(WARNING "LCI: this LCI has no reconfigure_peers, so a rescale can "
                      "keep every process but not remove or add any.")
    endif()
    set(RECONVERSE_LCI_RECONFIGURE ${RECONVERSE_LCI_RECONFIGURE}
        CACHE INTERNAL "LCI can change the set of processes")
    set(RECONVERSE_ENABLE_COMM_LCI2 ON PARENT_SCOPE)
  elseif(_lci_no_backend)
    message(WARNING "${_lci_no_backend} The LCI backend is not enabled.")
  else()
    message(
      WARNING
        "LCIv2 is not found. The LCI backend is not enabled. Try setting RECONVERSE_AUTOFETCH_LCI2=ON to fetch LCIv2 automatically."
    )
  endif()
endif()
