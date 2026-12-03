# SPDX-License-Identifier: Apache-2.0
#
# Script-mode test: the installed Lightweight package of a build with the SQLite3 driver must serve a standalone
# consumer (src/tests/package_consumer): every installed header compiles on its own, and a program opening an
# in-memory SQLite database builds and runs. With -DMODULES=ON the consumer imports the Lightweight module instead.
# Run with:
#   cmake -DBUILD_DIR=<build tree> -DSOURCE_DIR=<repo root> [-DMODULES=ON] [-DPACKAGE_MODULES=ON] [-DSHARED=ON]
#         [-DGENERATOR=..]
#         [-DTOOLCHAIN_FILE=..] [-DTARGET_TRIPLET=..] [-DPREFIX_PATH=a|b] [-DBUILD_TYPE=..] [-DCXX_COMPILER=..]
#         [-DMAKE_PROGRAM=..] [-DLIBDIR=..] [-DCOMPILE_FLAGS=..] [-DLINK_FLAGS=..]
#         -P cmake/tests/SqlitePackageConsumerTest.cmake
# Registered as the `SqlitePackageConsumerTest` and `SqliteModuleConsumerTest` CTests; the toolchain settings are
# forwarded from the parent build so the consumer is configured exactly like the library was (as ProfilesPackageTest
# does).
#
# On Windows, the consumer of a shared build runs with nothing but the install tree and the system directories on its
# search path, so it proves the Runtime component carries every DLL Lightweight.dll loads.

cmake_minimum_required(VERSION 3.25)

if(NOT LIBDIR)
    set(LIBDIR lib)
endif()

foreach(_required BUILD_DIR SOURCE_DIR)
    if(NOT DEFINED ${_required})
        message(FATAL_ERROR "SqlitePackageConsumerTest: pass -D${_required}=<path>")
    endif()
endforeach()

if(MODULES)
    set(_mode module)
    set(_consumer_name module_consumer)
else()
    set(_mode package)
    set(_consumer_name package_consumer)
endif()
set(_test_dir "${BUILD_DIR}/sqlite-pkg-test/${_mode}")
set(_prefix "${_test_dir}/prefix")
set(_consumer_build "${_test_dir}/consumer-build")

file(REMOVE_RECURSE "${_test_dir}")
file(MAKE_DIRECTORY "${_test_dir}")

function(run_step description)
    execute_process(COMMAND ${ARGN} RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
    if(NOT _rc EQUAL 0)
        message(FATAL_ERROR "SqlitePackageConsumerTest: ${description} failed (${_rc})\n${_out}\n${_err}")
    endif()
    # The consumer's configure output names the package's driver set and Lightweight_SQLITE3_SHARED. A ';' (between
    # driver names) is shown as ',' so that the list below does not split the line at it.
    string(REPLACE ";" "," _out "${_out}")
    string(REGEX MATCHALL "PackageConsumer: [^\n]*" _lines "${_out}")
    foreach(_line IN LISTS _lines)
        message(STATUS "${_line}")
    endforeach()
endfunction()

# 1. Install the current build into a fresh prefix.
set(_config_args "")
if(BUILD_TYPE)
    set(_config_args --config "${BUILD_TYPE}")
endif()
foreach(_component Development Runtime)
    run_step("install (${_component})"
        "${CMAKE_COMMAND}" --install "${BUILD_DIR}" --prefix "${_prefix}" --component ${_component} ${_config_args})
endforeach()

# 2. Configure and build the consumer against the installed package, like the parent build. Seed the consumer's cache
# from a script: a ';'-separated CMAKE_PREFIX_PATH cannot survive being passed through a command line.
set(_preload "${_test_dir}/preload.cmake")
set(_prefix_path "${_prefix}")
if(PREFIX_PATH)
    string(REPLACE "|" ";" PREFIX_PATH "${PREFIX_PATH}")
    list(APPEND _prefix_path ${PREFIX_PATH})
endif()
file(WRITE "${_preload}" "set(CMAKE_PREFIX_PATH \"${_prefix_path}\" CACHE STRING \"\")\n")
set(_forward -C "${_preload}")
foreach(_pair CMAKE_TOOLCHAIN_FILE:TOOLCHAIN_FILE VCPKG_TARGET_TRIPLET:TARGET_TRIPLET
              CMAKE_BUILD_TYPE:BUILD_TYPE CMAKE_CXX_COMPILER:CXX_COMPILER CMAKE_MAKE_PROGRAM:MAKE_PROGRAM)
    string(REPLACE ":" ";" _pair_parts "${_pair}")
    list(GET _pair_parts 0 _name)
    list(GET _pair_parts 1 _var)
    if(${_var})
        list(APPEND _forward "-D${_name}=${${_var}}")
    endif()
endforeach()
# vcpkg would copy the DLLs the consumer needs next to it, and the run below must find them in the install tree.
list(APPEND _forward -DVCPKG_APPLOCAL_DEPS=OFF)
if(MODULES)
    list(APPEND _forward -DLIGHTWEIGHT_CONSUMER_MODULES=ON)
endif()
# Whether the package exports its module: the include-based consumer then builds one target (see its CMakeLists.txt).
if(PACKAGE_MODULES)
    list(APPEND _forward -DLIGHTWEIGHT_PACKAGE_HAS_MODULES=ON)
endif()
# Sanitizer / coverage flags of the parent build (space separated): an instrumented library needs an equally
# instrumented consumer.
if(COMPILE_FLAGS)
    list(APPEND _forward "-DCMAKE_CXX_FLAGS=${COMPILE_FLAGS}")
endif()
if(LINK_FLAGS)
    list(APPEND _forward "-DCMAKE_EXE_LINKER_FLAGS=${LINK_FLAGS}")
endif()
if(GENERATOR)
    list(APPEND _forward -G "${GENERATOR}")
    # A multi-config consumer would otherwise generate every configuration, but only BUILD_TYPE was installed, so the
    # imported target has no library for the others.
    if(BUILD_TYPE AND GENERATOR MATCHES "Visual Studio|Xcode|Multi-Config")
        list(APPEND _forward "-DCMAKE_CONFIGURATION_TYPES=${BUILD_TYPE}")
    endif()
endif()

message(STATUS "SqlitePackageConsumerTest: consumer configure arguments: ${_forward}")
run_step("consumer configure"
    "${CMAKE_COMMAND}" -S "${SOURCE_DIR}/src/tests/package_consumer" -B "${_consumer_build}" ${_forward})
run_step("consumer build"
    "${CMAKE_COMMAND}" --build "${_consumer_build}" ${_config_args})

# 3. Run it with the installed libraries on the search path.
find_program(_consumer ${_consumer_name} PATHS "${_consumer_build}" "${_consumer_build}/${BUILD_TYPE}"
    NO_DEFAULT_PATH REQUIRED)
if(WIN32)
    # The install tree and the system directories only. A static library's dependencies are the application's to
    # ship, so for a static build the package directories (vcpkg's DLLs) are searched as well. An instrumented build
    # needs its compiler's sanitizer runtime.
    file(TO_CMAKE_PATH "$ENV{SystemRoot}" _system_root)
    set(_search_path "${_prefix}/bin" "${_system_root}/System32" "${_system_root}")
    if(NOT SHARED AND PREFIX_PATH)
        foreach(_dir IN LISTS PREFIX_PATH)
            if(EXISTS "${_dir}/bin")
                list(APPEND _search_path "${_dir}/bin")
            endif()
        endforeach()
    endif()
    if(COMPILE_FLAGS AND CXX_COMPILER)
        get_filename_component(_compiler_dir "${CXX_COMPILER}" DIRECTORY)
        list(APPEND _search_path "${_compiler_dir}")
    endif()
    list(JOIN _search_path ";" _joined)
    set(ENV{PATH} "${_joined}")
else()
    if(APPLE)
        set(_runtime_var DYLD_LIBRARY_PATH)
    else()
        set(_runtime_var LD_LIBRARY_PATH)
    endif()
    set(_search_path "${_prefix}/${LIBDIR}")
    if(PREFIX_PATH)
        foreach(_dir IN LISTS PREFIX_PATH)
            if(EXISTS "${_dir}/lib")
                list(APPEND _search_path "${_dir}/lib")
            endif()
        endforeach()
    endif()
    list(JOIN _search_path ":" _joined)
    set(ENV{${_runtime_var}} "${_joined}:$ENV{${_runtime_var}}")
endif()
run_step("consumer run" "${_consumer}")
message(STATUS "SqlitePackageConsumerTest (${_mode}): ok")
