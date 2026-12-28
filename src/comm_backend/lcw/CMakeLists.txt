if(RECONVERSE_TRY_ENABLE_COMM_LCW)
  find_package(
    LCW
    CONFIG
    HINTS
    ${LCI_ROOT}
    $ENV{LCI_ROOT}
    PATH_SUFFIXES
    lib/cmake
    lib64/cmake)
  if(NOT LCW_FOUND)
    message(STATUS "Existing LCW installation not found.")
  else()
    message(STATUS "Existing LCW installation found.")
    set(RECONVERSE_ENABLE_COMM_LCW ON)
  endif()

  if(NOT RECONVERSE_ENABLE_COMM_LCW AND RECONVERSE_AUTOFETCH_LCW)
    if(FETCHCONTENT_SOURCE_DIR_LCW)
      message(
        STATUS
          "LCW will be include through FetchContent from ${FETCHCONTENT_SOURCE_DIR_LCW}"
      )
    else()
      message(
        STATUS
          "LCW will be include throught FetchContent from GIT_TAG ${RECONVERSE_AUTOFETCH_LCW_TAG}"
      )
    endif()
    # When reconverse has not fetched LCI itself, LCW fetches LCI at
    # LCW_FETCH_LCI_TAG. Make that the commit reconverse pins: LCW's own
    # default (f72956b) has a bundled UCX that GCC 15 does not compile.
    if(NOT DEFINED LCW_FETCH_LCI_TAG)
      set(LCW_FETCH_LCI_TAG "${RECONVERSE_AUTOFETCH_LCI2_TAG}"
          CACHE STRING "The LCI commit LCW fetches when no LCI is found")
    endif()
    include(FetchContent)
    FetchContent_Declare(
      lcw
      GIT_REPOSITORY https://github.com/jiakunyan/lcw.git
      GIT_TAG ${RECONVERSE_AUTOFETCH_LCW_TAG})
    # The first declaration of lci is the one used: LCW's names uiuc-hpc/lci,
    # which does not have the commit of a RECONVERSE_SHRINK_EXPAND build.
    if(LCW_FETCH_LCI_TAG STREQUAL RECONVERSE_RESCALE_LCI2_TAG)
      FetchContent_Declare(
        lci
        GIT_REPOSITORY https://github.com/charmplusplus/lci.git
        GIT_TAG ${LCW_FETCH_LCI_TAG})
    endif()
    FetchContent_MakeAvailable(lcw)
    set(RECONVERSE_ENABLE_COMM_LCW ON)
  endif()

  if(RECONVERSE_ENABLE_COMM_LCW)
    message(STATUS "LCW found. Enabling LCW backend.")
    # LCW is a private dependency of reconverse
    # but we need to link it publicly in case reconverse is built as a static library
    target_link_libraries(reconverse PUBLIC LCW::lcw)
    target_sources(reconverse PRIVATE comm_backend_lcw.cpp)
    # MPI interop over LCW's MPI backend: the backend passes the program's
    # communicator to LCW (lcw_mpi.hpp) and calls MPI itself, so reconverse
    # links MPI too, but only when LCW has that backend, which its
    # lcw_config.hpp says. If that file is not found, MPI is tried anyway;
    # comm_backend_lcw.h makes the same test when compiling.
    set(_lcw_config "")
    if(lcw_BINARY_DIR)
      file(GLOB_RECURSE _lcw_config ${lcw_BINARY_DIR}/lcw_config.hpp)
    else()
      get_target_property(_lcw_includes LCW::lcw INTERFACE_INCLUDE_DIRECTORIES)
      if(_lcw_includes)
        # find_file keeps its result in the cache and would not look again:
        # drop it, so that a build directory reconfigured against another
        # LCW install reads that install's lcw_config.hpp.
        unset(_lcw_config_file CACHE)
        find_file(_lcw_config_file lcw_config.hpp PATHS ${_lcw_includes}
                  NO_DEFAULT_PATH)
        if(_lcw_config_file)
          set(_lcw_config ${_lcw_config_file})
        endif()
      endif()
    endif()
    set(_lcw_has_mpi ON)
    if(_lcw_config)
      list(GET _lcw_config 0 _lcw_config)
      file(STRINGS ${_lcw_config} _lcw_mpi_define
           REGEX "^#define LCW_ENABLE_BACKEND_MPI")
      if(NOT _lcw_mpi_define)
        set(_lcw_has_mpi OFF)
      endif()
    endif()
    if(NOT _lcw_has_mpi)
      message(STATUS "MPI interop over LCW: not built (LCW has no MPI backend).")
    else()
      find_package(MPI COMPONENTS CXX)
      if(MPI_CXX_FOUND)
        target_link_libraries(reconverse PRIVATE MPI::MPI_CXX)
        set(RECONVERSE_LCW_FOUND_MPI ON PARENT_SCOPE)
        message(STATUS "MPI interop over LCW: built.")
      else()
        message(
          WARNING
            "MPI (C++) was not found, so MPI interop over LCW is not built: CmiInteropMpiTransport returns 0, and a program that owns MPI gets no LCW transport on its communicator."
        )
      endif()
    endif()
    set(RECONVERSE_ENABLE_COMM_LCW ON PARENT_SCOPE)
  else()
    message(
      WARNING
        "LCW is not found. The LCW backend is not enabled. Try setting RECONVERSE_AUTOFETCH_LCW=ON to fetch LCW automatically."
    )
  endif()
endif()
