#=============================================================================
# Copyright 2024 Kitware, Inc.
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
# http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.
#=============================================================================

# This module produces the "HWLOC" link target which carries with it all the
# necessary interface properties.  If the HWLOC_ROOT_DIR CMake or HWLOC environment
# variable are present then they are used to guide the search; otherwise
# HWLOC_ROOT (CMake or environment variable) adds a prefix to the default search.
# HWLOC_INCLUDE_DIR and HWLOC_LIBRARY may also be given directly.
#
# The library is found under its Unix names (libhwloc.so, .dylib, .a) and its
# Windows names (hwloc.lib, libhwloc.lib, as installed by vcpkg and by the
# hwloc Windows release). Cygwin's CMake looks only for the Unix-style names
# by default, so a Windows hwloc was never found there.
#
if(NOT HWLOC_FOUND AND NOT TARGET HWLOC)
  if(NOT HWLOC_ROOT_DIR AND DEFINED ENV{HWLOC})
    set(HWLOC_ROOT_DIR $ENV{HWLOC})
  endif()
  if(HWLOC_ROOT_DIR)
    set(HWLOC_ROOT_DIR ${HWLOC_ROOT_DIR} CACHE STRING "Root directory for HWLOC")

    # Save the existing prefix options
    set(_CMAKE_PREFIX_PATH ${CMAKE_PREFIX_PATH})
    set(_CMAKE_LIBRARY_PATH ${CMAKE_LIBRARY_PATH})
    set(CMAKE_PREFIX_PATH ${HWLOC_ROOT_DIR})
    unset(CMAKE_LIBRARY_PATH)
    set(_HWLOC_FIND_OPTS
      NO_CMAKE_ENVIRONMENT_PATH
      NO_SYSTEM_ENVIRONMENT_PATH
      NO_CMAKE_SYSTEM_PATH
      NO_CMAKE_FIND_ROOT_PATH
    )
  endif()

  find_path(HWLOC_INCLUDE_DIR hwloc.h
    PATH_SUFFIXES include
    ${_HWLOC_FIND_OPTS})
  # Also accept the Windows names (hwloc.lib, libhwloc.lib) on every
  # platform: Cygwin's CMake drives MSVC but searches only for lib*.a and
  # lib*.dll.a.
  # Quoted, so that empty elements survive: native Windows CMake starts with
  # the prefixes "" and "lib".
  set(_HWLOC_SAVED_PREFIXES "${CMAKE_FIND_LIBRARY_PREFIXES}")
  set(_HWLOC_SAVED_SUFFIXES "${CMAKE_FIND_LIBRARY_SUFFIXES}")
  list(APPEND CMAKE_FIND_LIBRARY_PREFIXES "" lib)
  list(APPEND CMAKE_FIND_LIBRARY_SUFFIXES .lib)
  list(REMOVE_DUPLICATES CMAKE_FIND_LIBRARY_PREFIXES)
  list(REMOVE_DUPLICATES CMAKE_FIND_LIBRARY_SUFFIXES)
  find_library(HWLOC_LIBRARY
    NAMES hwloc
    PATH_SUFFIXES lib
    ${_HWLOC_FIND_OPTS})
  set(CMAKE_FIND_LIBRARY_PREFIXES "${_HWLOC_SAVED_PREFIXES}")
  set(CMAKE_FIND_LIBRARY_SUFFIXES "${_HWLOC_SAVED_SUFFIXES}")

  if(HWLOC_ROOT_DIR)
    # Restore the existing prefix options
    set(CMAKE_PREFIX_PATH ${_CMAKE_PREFIX_PATH})
    set(CMAKE_LIBRARY_PATH ${_CMAKE_LIBRARY_PATH})
  endif()

  include(FindPackageHandleStandardArgs)
  find_package_handle_standard_args(HWLOC
    FOUND_VAR HWLOC_FOUND
    REQUIRED_VARS HWLOC_INCLUDE_DIR HWLOC_LIBRARY
  )
endif()

if(HWLOC_FOUND AND NOT TARGET HWLOC)
  add_library(HWLOC::HWLOC UNKNOWN IMPORTED)
  set_target_properties(HWLOC::HWLOC PROPERTIES
    IMPORTED_LOCATION ${HWLOC_LIBRARY}
    INTERFACE_INCLUDE_DIRECTORIES ${HWLOC_INCLUDE_DIR}
  )
endif()