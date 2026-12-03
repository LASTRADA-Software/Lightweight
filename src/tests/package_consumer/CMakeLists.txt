# SPDX-License-Identifier: Apache-2.0
#
# Standalone consumer of the *installed* Lightweight package built with the SQLite3 driver. Built by
# cmake/tests/SqlitePackageConsumerTest.cmake (CTests `SqlitePackageConsumerTest` and `SqliteModuleConsumerTest`).
#
# - LIGHTWEIGHT_CONSUMER_MODULES OFF (the default): every installed header compiles on its own (one generated
#   translation unit per header, each including exactly that header), and `package_consumer` (main.cpp) includes
#   <Lightweight/Lightweight.hpp>, opens an in-memory SQLite database and reads `SELECT 1`.
# - LIGHTWEIGHT_CONSUMER_MODULES ON: `module_consumer` (module_main.cpp) does the same through `import Lightweight;`.
#   It needs a package installed from a build with LIGHTWEIGHT_BUILD_MODULES=ON.

cmake_minimum_required(VERSION 3.25)
project(LightweightPackageConsumer CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(LIGHTWEIGHT_CONSUMER_MODULES "Build the consumer that imports the Lightweight module" OFF)
option(LIGHTWEIGHT_PACKAGE_HAS_MODULES "The package was installed from a build with LIGHTWEIGHT_BUILD_MODULES=ON" OFF)

find_package(Lightweight CONFIG REQUIRED)

if(NOT "SQLITE3" IN_LIST Lightweight_DRIVERS)
    message(FATAL_ERROR
        "The installed Lightweight package lacks the SQLite3 driver (Lightweight_DRIVERS: ${Lightweight_DRIVERS})")
endif()
if(NOT DEFINED Lightweight_SQLITE3_SHARED)
    message(FATAL_ERROR "The installed Lightweight package does not define Lightweight_SQLITE3_SHARED")
endif()
message(STATUS "PackageConsumer: Lightweight_DRIVERS=${Lightweight_DRIVERS}")
message(STATUS "PackageConsumer: Lightweight_SQLITE3_SHARED=${Lightweight_SQLITE3_SHARED}")

if(LIGHTWEIGHT_CONSUMER_MODULES)
    if(CMAKE_VERSION VERSION_LESS "3.28")
        message(FATAL_ERROR "Importing the Lightweight module needs CMake 3.28 or newer (this is ${CMAKE_VERSION})")
    endif()
    add_executable(module_consumer module_main.cpp)
    target_link_libraries(module_consumer PRIVATE Lightweight::Lightweight)
    set_target_properties(module_consumer PROPERTIES CXX_SCAN_FOR_MODULES ON)
    return()
endif()

# What follows imports no module, so it is not scanned for imports.
set(CMAKE_CXX_SCAN_FOR_MODULES OFF)

# The installed headers: below the include directory the imported target names, in its Lightweight/ subdirectory.
get_target_property(_lw_include_dirs Lightweight::Lightweight INTERFACE_INCLUDE_DIRECTORIES)
set(_lw_header_root)
foreach(_dir IN LISTS _lw_include_dirs)
    if(EXISTS "${_dir}/Lightweight/Lightweight.hpp")
        set(_lw_header_root "${_dir}/Lightweight")
        break()
    endif()
endforeach()
if(NOT _lw_header_root)
    message(FATAL_ERROR "No installed Lightweight/Lightweight.hpp below ${_lw_include_dirs}")
endif()

file(GLOB_RECURSE _lw_headers RELATIVE "${_lw_header_root}" "${_lw_header_root}/*.hpp")
# Async/Sender.hpp adapts the async API to stdexec senders for an application that uses stdexec itself: it includes
# <stdexec/execution.hpp>, which the application provides (Lightweight links stdexec privately and installs none).
list(FILTER _lw_headers EXCLUDE REGEX "^Async/Sender[.]hpp$")

# A package with ODBC installs the SqlBackup engine. These of its headers include libzip's <zip.h>, so they compile
# only where libzip is found; every other header must compile without it. libzip is searched the way the library's
# own build searches it: a CMake package (libzip::zip) on Windows, pkg-config elsewhere. Elsewhere not as a CMake
# package: Ubuntu's libzip-dev ships a config whose targets file names the zipcmp/zipmerge/ziptool programs of other
# packages and fails find_package outright. Where its link interface names libzip (a static or a modules build), the
# package's config has already found it the same way (libzip::zip, or the target `zip` from pkg-config). Without
# libzip the configure fails rather than check fewer headers.
set(_lw_libzip_headers
    SqlBackup/Backup.hpp
    SqlBackup/Common.hpp
    SqlBackup/ConnectionPool.hpp
    SqlBackup/Restore.hpp
    Zip/ZipArchive.hpp
    Zip/ZipEntry.hpp
    Zip/ZipError.hpp
)
set(_lw_libzip)
if(EXISTS "${_lw_header_root}/Zip")
    if(WIN32 AND NOT TARGET libzip::zip)
        find_package(libzip CONFIG QUIET)
    endif()
    if(TARGET libzip::zip)
        set(_lw_libzip libzip::zip)
    elseif(TARGET zip)
        set(_lw_libzip zip) # created by the package's config from pkg-config's libzip
    elseif(NOT WIN32)
        find_package(PkgConfig QUIET)
        if(PKG_CONFIG_FOUND)
            pkg_check_modules(LIBZIP QUIET IMPORTED_TARGET libzip)
        endif()
        if(TARGET PkgConfig::LIBZIP)
            set(_lw_libzip PkgConfig::LIBZIP)
        endif()
    endif()
    if(NOT _lw_libzip)
        message(FATAL_ERROR
            "The package installs Zip/ and SqlBackup headers that include <zip.h>, but libzip was not found")
    endif()
    list(REMOVE_ITEM _lw_headers ${_lw_libzip_headers})
else()
    set(_lw_libzip_headers)
endif()
list(LENGTH _lw_headers _lw_header_count)
list(LENGTH _lw_libzip_headers _lw_libzip_header_count)
math(EXPR _lw_header_count "${_lw_header_count} + ${_lw_libzip_header_count}")
message(STATUS "PackageConsumer: one translation unit per installed header (${_lw_header_count})")

# One translation unit per header in _lw_headers, each including exactly that header; returns the list in OUT_VAR.
function(lw_header_units OUT_VAR)
    set(_units)
    foreach(_header IN LISTS ARGN)
        string(MAKE_C_IDENTIFIER "${_header}" _unit)
        set(_unit "${CMAKE_CURRENT_BINARY_DIR}/headers/${_unit}.cpp")
        file(CONFIGURE OUTPUT "${_unit}" CONTENT "#include <Lightweight/${_header}>\n" @ONLY)
        list(APPEND _units "${_unit}")
    endforeach()
    set(${OUT_VAR} ${_units} PARENT_SCOPE)
endfunction()

lw_header_units(_lw_header_units ${_lw_headers})
if(_lw_libzip_headers)
    lw_header_units(_lw_libzip_header_units ${_lw_libzip_headers})
endif()

if(LIGHTWEIGHT_PACKAGE_HAS_MODULES)
    # A package built with modules exports its module with Lightweight::Lightweight, and CMake 3.28 synthesizes a
    # target that builds that module for every target linking it, whether or not the target scans for imports. Two
    # consuming targets with the same settings got the same synthesized name, and ninja refused the build ("multiple
    # rules generate ...@synth_..."). So against such a package the header translation units are compiled into the
    # one consumer target. Against a package without modules the consumer keeps two targets linking the package, as
    # applications do.
    add_executable(package_consumer main.cpp ${_lw_header_units} ${_lw_libzip_header_units})
    target_link_libraries(package_consumer PRIVATE Lightweight::Lightweight ${_lw_libzip})
    return()
endif()

add_library(installed_headers OBJECT ${_lw_header_units})
target_link_libraries(installed_headers PRIVATE Lightweight::Lightweight)

add_executable(package_consumer main.cpp)
target_link_libraries(package_consumer PRIVATE Lightweight::Lightweight)
# Built with the executable, so that the consumer build fails when a header does not compile on its own.
add_dependencies(package_consumer installed_headers)

if(_lw_libzip_headers)
    add_library(installed_libzip_headers OBJECT ${_lw_libzip_header_units})
    target_link_libraries(installed_libzip_headers PRIVATE Lightweight::Lightweight ${_lw_libzip})
    add_dependencies(package_consumer installed_libzip_headers)
endif()
