cmake_minimum_required(VERSION 3.21 FATAL_ERROR)

list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")

include(Version)
GetVersionInformation(LIGHTWEIGHT_VERSION LIGHTWEIGHT_VERSION_STRING)
file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/version.txt" "${LIGHTWEIGHT_VERSION_STRING}")
project(Lightweight VERSION "${LIGHTWEIGHT_VERSION}" LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
set(CMAKE_COLOR_DIAGNOSTICS ON)

# These developer switches have generic names a host project may use for its own build. Embedded,
# they are shadowed as OFF in this directory, so a host's value cannot instrument Lightweight's
# targets or add its coverage targets, and option() below leaves no cache entry in the host.
if(NOT PROJECT_IS_TOP_LEVEL)
    foreach(_lightweight_developer_option
            ENABLE_TIDY
            PEDANTIC_COMPILER PEDANTIC_COMPILER_WERROR
            ENABLE_SANITIZER_ADDRESS ENABLE_SANITIZER_UNDEFINED ENABLE_SANITIZER_THREAD
            ENABLE_COVERAGE)
        set(${_lightweight_developer_option} OFF)
    endforeach()
    unset(_lightweight_developer_option)
endif()

include(ClangTidy)
include(PedanticCompiler)
include(Sanitizers)
include(Coverage)
include(GNUInstallDirs)

# Compile-time driver set. Each enabled driver defines LIGHTWEIGHT_DRIVER_<NAME>=1 on the
# Lightweight target. Validated here, before any dependency is resolved, so a typo fails fast.
set(LIGHTWEIGHT_KNOWN_DRIVERS ODBC SQLITE3)
set(LIGHTWEIGHT_DRIVERS "ODBC" CACHE STRING "Semicolon-separated list of database drivers to build (known: ${LIGHTWEIGHT_KNOWN_DRIVERS})")
list(REMOVE_DUPLICATES LIGHTWEIGHT_DRIVERS)
if(NOT LIGHTWEIGHT_DRIVERS)
    message(FATAL_ERROR "LIGHTWEIGHT_DRIVERS must name at least one driver")
endif()
foreach(_lw_driver IN LISTS LIGHTWEIGHT_DRIVERS)
    if(NOT _lw_driver IN_LIST LIGHTWEIGHT_KNOWN_DRIVERS)
        message(FATAL_ERROR "Unknown driver '${_lw_driver}' in LIGHTWEIGHT_DRIVERS; known drivers: ${LIGHTWEIGHT_KNOWN_DRIVERS} (names are case-sensitive)")
    endif()
endforeach()
unset(_lw_driver)
# Whether the ODBC driver is built. The tools (dbtool, ddl2cpp, large-db-generator, dbtool-gui and
# Lightweight::Profiles), the SqlBackup engine with Zip/, the chinook example and their tests run on ODBC
# only: without it they are skipped, and libzip and nlohmann_json are not resolved. The options that select
# them keep their values, so adding ODBC back builds them again.
# A plain variable (not cached), so an embedding project's cache keeps no entry of it; the whole build asks this one.
if("ODBC" IN_LIST LIGHTWEIGHT_DRIVERS)
    set(LIGHTWEIGHT_HAS_ODBC ON)
else()
    set(LIGHTWEIGHT_HAS_ODBC OFF)
    message(STATUS "Lightweight: LIGHTWEIGHT_DRIVERS (${LIGHTWEIGHT_DRIVERS}) has no ODBC: not building dbtool, "
                   "ddl2cpp, large-db-generator, dbtool-gui, Lightweight::Profiles, the SqlBackup engine (and Zip), "
                   "the chinook example, and their tests")
endif()

# Compiler-cache launcher selection: pace-cc (when a pace-kv daemon answers)
# -> ccache -> none; sccache only with -DALLOW_SCCACHE_FALLBACK=ON. Included
# before any fetched dependency (the CPMAddPackage calls below) so those get
# cached too. See cmake/CompileCache.cmake for the full selection logic; it
# declares its own USE_COMPILER_CACHE/PACE_ADDR options. Only for a top-level
# build: when Lightweight is embedded, the compiler launcher, its cache options
# and the path maps rooted at the source tree are the host project's to choose.
if(PROJECT_IS_TOP_LEVEL)
    include(CompileCache)
endif()

find_package(reflection-cpp 0.5.0 QUIET)
find_package(Catch2 CONFIG REQUIRED)
find_package(yaml-cpp CONFIG REQUIRED)
if(LIGHTWEIGHT_HAS_ODBC)
    # Only the SqlBackup engine (ODBC-only) reads JSON.
    find_package(nlohmann_json CONFIG QUIET)
endif()

option(LIGHTWEIGHT_CXX26_REFLECTION "Enable experimental reflection support from C++26" OFF)
option(LIGHTWEIGHT_BUILD_MODULES "Build Lightweight as C++20 modules (requires CMake 3.28+)" OFF)

# A modules build compiles without a compiler launcher: a launcher keying on the preprocessed source fails on the
# module scanning flags (see cmake/CompileCache.cmake), so a modules build loses the compiler cache, and only it does.
# The launchers are set empty rather than unset: an empty normal variable also shadows one given as a cache entry (-D, a
# preset, the environment), and CompileCache.cmake keeps them defined on purpose. Scanning needs nothing here: the
# module's own sources (a CXX_MODULES file set) are always scanned, and the examples that import the module set
# CXX_SCAN_FOR_MODULES on their targets.
if(LIGHTWEIGHT_BUILD_MODULES)
    if(CMAKE_CXX_COMPILER_LAUNCHER)
        message(STATUS "Lightweight: modules build, so compiling without the launcher ${CMAKE_CXX_COMPILER_LAUNCHER}")
    endif()
    set(CMAKE_C_COMPILER_LAUNCHER "")
    set(CMAKE_CXX_COMPILER_LAUNCHER "")
endif()

# Shared library default: ON for Windows (DLL), OFF for other platforms
set(LIGHTWEIGHT_BUILD_SHARED_DEFAULT OFF)
if(WIN32)
    set(LIGHTWEIGHT_BUILD_SHARED_DEFAULT ON)
endif()
option(LIGHTWEIGHT_BUILD_SHARED "Build Lightweight as a shared library" ${LIGHTWEIGHT_BUILD_SHARED_DEFAULT})

# Component build options
option(LIGHTWEIGHT_BUILD_TESTS "Build Lightweight tests" ON)
option(LIGHTWEIGHT_BUILD_TOOLS "Build Lightweight tools (needs ODBC in LIGHTWEIGHT_DRIVERS)" ON)
option(LIGHTWEIGHT_INSTALL_RUNTIME_DEPENDENCIES "Install the transitive runtime DLLs of a shared library and of the tools next to them (Windows). Turn off when a package manager such as vcpkg already installs them" ON)
option(LIGHTWEIGHT_BUILD_EXAMPLES "Build Lightweight examples" ON)
option(LIGHTWEIGHT_BUILD_BENCHMARK "Build Lightweight benchmark" OFF)

# Auto-enable large-db-generator in Debug builds by default
set(LIGHTWEIGHT_BUILD_LARGEDB_TOOL_DEFAULT OFF)
if(CMAKE_BUILD_TYPE STREQUAL "Debug")
    set(LIGHTWEIGHT_BUILD_LARGEDB_TOOL_DEFAULT ON)
endif()
option(LIGHTWEIGHT_BUILD_LARGEDB_TOOL "Build large database generator tool (needs ODBC in LIGHTWEIGHT_DRIVERS)"
       ${LIGHTWEIGHT_BUILD_LARGEDB_TOOL_DEFAULT})
unset(LIGHTWEIGHT_BUILD_LARGEDB_TOOL_DEFAULT)

# GUI tool (Qt 6) — opt-in. If ON we auto-probe common Qt install locations
# (C:/Qt, Homebrew qt@6, ~/Qt) and fall back gracefully if nothing is found.
option(LIGHTWEIGHT_BUILD_GUI "Build the Qt 6 dbtool GUI (src/tools/dbtool-gui; needs ODBC in LIGHTWEIGHT_DRIVERS)" OFF)

option(LIGHTWEIGHT_BUILD_DOCUMENTATION "Create and install the HTML based API documentation (requires Doxygen)" OFF)
option(LIGHTWEIGHT_DOCS_WARN_AS_ERROR "Treat Doxygen warnings as errors" OFF)

# Optional Tracy profiler integration. When ON, fetches Tracy
# via vcpkg if available, otherwise via CPM
option(LIGHTWEIGHT_ENABLE_TRACY "Enable Tracy profiler instrumentation in the Lightweight library and downstream code" OFF)

# Built-in statistics collection (counters + latency histograms, read back via
# SqlStatistics::Snapshot()) is always compiled in and toggled at runtime via
# SqlStatistics::Enable()/Disable() — OFF by default, so a process that never calls Enable() pays
# only the one relaxed atomic load per instrumented call site. Independent of Tracy: when Tracy is
# ALSO enabled below and collection is runtime-enabled, every recorded sample is additionally
# emitted as a Tracy plot.

if(LIGHTWEIGHT_BUILD_MODULES)
    if(CMAKE_VERSION VERSION_LESS "3.28")
        message(FATAL_ERROR "C++20 module support requires CMake 3.28 or higher. Current version: ${CMAKE_VERSION}")
    endif()
    message(STATUS "C++20 module build enabled.")
endif()

if(LIGHTWEIGHT_CXX26_REFLECTION)
    add_definitions(-DLIGHTWEIGHT_CXX26_REFLECTION)
    set(CMAKE_CXX_STANDARD 26)
    message(STATUS "C++26 reflection support enabled.")
endif()

set(CPM_DOWNLOAD_VERSION 0.40.2)
if(CPM_SOURCE_CACHE)
    set(CPM_DOWNLOAD_LOCATION "${CPM_SOURCE_CACHE}/cpm/CPM_${CPM_DOWNLOAD_VERSION}.cmake")
elseif(DEFINED ENV{CPM_SOURCE_CACHE})
    set(CPM_DOWNLOAD_LOCATION "$ENV{CPM_SOURCE_CACHE}/cpm/CPM_${CPM_DOWNLOAD_VERSION}.cmake")
else()
    set(CPM_DOWNLOAD_LOCATION "${CMAKE_BINARY_DIR}/cmake/CPM_${CPM_DOWNLOAD_VERSION}.cmake")
endif()

if(NOT (EXISTS ${CPM_DOWNLOAD_LOCATION}))
    message(STATUS "Downloading CPM.cmake to ${CPM_DOWNLOAD_LOCATION}")
    file(DOWNLOAD
         https://github.com/cpm-cmake/CPM.cmake/releases/download/v${CPM_DOWNLOAD_VERSION}/CPM.cmake
         ${CPM_DOWNLOAD_LOCATION}
    )
endif()

include(${CPM_DOWNLOAD_LOCATION})

if(reflection-cpp_FOUND)
    message(STATUS "reflection-cpp found: ${reflection-cpp_INCLUDE_DIRS}")
else()
    message(STATUS "reflection-cpp not found, downloading...")
    CPMAddPackage(
        NAME reflection-cpp
        GITHUB_REPOSITORY contour-terminal/reflection-cpp
        GIT_TAG v0.5.0
        EXCLUDE_FROM_ALL YES
        SYSTEM YES
    )
    # EXCLUDE_FROM_ALL drops reflection-cpp's install rules too, but the installed Lightweight package
    # needs it (find_dependency in Lightweight-config.cmake), so install it with the SDK component.
    # Embedded, this rule belongs to Lightweight's install rules like any other and is dropped with
    # them when the host adds Lightweight with EXCLUDE_FROM_ALL.
    install(CODE "
        set(_lightweight_install_component \"\${CMAKE_INSTALL_COMPONENT}\")
        set(CMAKE_INSTALL_COMPONENT Unspecified)
        include(\"${reflection-cpp_BINARY_DIR}/cmake_install.cmake\")
        set(CMAKE_INSTALL_COMPONENT \"\${_lightweight_install_component}\")
    " COMPONENT Development)
endif()

# Detect clang-cl (needed by the stdexec compat shim below, which must not pass cl-only flags to it).
set(CLANG_CL FALSE)
if(CMAKE_CXX_COMPILER_ID STREQUAL "Clang" AND CMAKE_CXX_COMPILER_FRONTEND_VARIANT STREQUAL "MSVC")
    set(CLANG_CL TRUE)
endif()

# stdexec (NVIDIA's reference implementation of std::execution / P2300 — the C++26 executors).
# Mandatory, first-class PUBLIC dependency of the Lightweight async layer. Resolve via
# find_package (a sufficiently new system/vcpkg install) first, falling back to CPM exactly like
# reflection-cpp/libzip. stdexec's core (static_thread_pool, async_scope, run_loop, schedulers) is
# header-only and does NOT need TBB — TBB is only used by stdexec's parallel algorithms.
#
# Single source of truth for the stdexec version. LIGHTWEIGHT_STDEXEC_GIT_TAG is the CPM
# fallback tag; LIGHTWEIGHT_STDEXEC_MIN_VERSION is the floor a system/vcpkg install must satisfy.
# The minimum exists because the stdexec 0.8.0 that current vcpkg baselines ship has a broken
# static_thread_pool execution domain on MSVC (its domain lacks `apply_sender`, so sync_wait /
# spawn / start_detached do not compile against the pool) and predates the `starts_on` adaptor;
# 0.9.0+ fixes this. That is also why stdexec is deliberately NOT listed in vcpkg.json: installing
# the 0.8.0 port would put its headers on the global vcpkg include path ahead of the CPM copy and
# shadow it. find_package still prefers a usable system/vcpkg stdexec when one is present; once a
# vcpkg baseline ships a new-enough port, re-add it to vcpkg.json and it is used automatically.
#
# NOTE: the floor is checked MANUALLY against stdexec_VERSION rather than passed to find_package().
# stdexec versions itself as 0.<paper-revision>.0 and its generated config-version file treats a
# differing minor as incompatible, so `find_package(stdexec 0.9.0)` would REJECT a perfectly good
# newer install (e.g. 0.11.0) and silently fall back to CPM. An unversioned find + an explicit
# VERSION_LESS check engages a usable install instead of always cloning.
set(LIGHTWEIGHT_STDEXEC_GIT_TAG "nvhpc-26.05" CACHE STRING
    "Git tag/branch of NVIDIA/stdexec fetched via CPM when no suitable system/vcpkg package is found")
set(LIGHTWEIGHT_STDEXEC_MIN_VERSION "0.9.0" CACHE STRING
    "Minimum stdexec version accepted from find_package (older has a broken static_thread_pool domain on MSVC)")

# Defaults for a CPM-fetched stdexec; a value the host project already set is left alone.
foreach(_lightweight_stdexec_option STDEXEC_BUILD_TESTS STDEXEC_BUILD_EXAMPLES STDEXEC_ENABLE_TBB)
    if(NOT DEFINED ${_lightweight_stdexec_option})
        set(${_lightweight_stdexec_option} OFF CACHE BOOL "")
    endif()
endforeach()
unset(_lightweight_stdexec_option)

find_package(stdexec CONFIG QUIET)
if(stdexec_FOUND AND stdexec_VERSION VERSION_LESS LIGHTWEIGHT_STDEXEC_MIN_VERSION)
    message(STATUS "stdexec ${stdexec_VERSION} found but < ${LIGHTWEIGHT_STDEXEC_MIN_VERSION}; using CPM fallback")
    set(stdexec_FOUND FALSE)
endif()
if(stdexec_FOUND)
    message(STATUS "stdexec ${stdexec_VERSION} found via find_package (vcpkg/system)")
else()
    message(STATUS "stdexec (>= ${LIGHTWEIGHT_STDEXEC_MIN_VERSION}) not found, "
                   "downloading ${LIGHTWEIGHT_STDEXEC_GIT_TAG} via CPM...")

    # stdexec derives its own project VERSION from the `Revision: N` line of execution.bs, which its
    # CMakeLists downloads from raw.githubusercontent.com at configure time -- with no status check.
    # A failed or truncated fetch leaves an empty file behind and the configure dies inside stdexec:
    #
    #   string sub-command REGEX, mode REPLACE needs at least 6 arguments total to command.
    #   VERSION "0..0" format invalid.
    #
    # That has broken CI legs at random (a network blip on one job while its siblings passed). Seed
    # the file ourselves so a configure never depends on that fetch: stdexec skips its own download
    # when the file already exists. We still try the network first, so the version it reports stays
    # accurate when the fetch works, and fall back to a pinned revision when it does not.
    set(LIGHTWEIGHT_STDEXEC_BS_REVISION_FALLBACK "11" CACHE STRING
        "Revision recorded in the seeded execution.bs when the live copy cannot be fetched; only feeds \
stdexec's own project(VERSION), which Lightweight does not consume")
    # CPM resolves stdexec through FetchContent, whose per-package binary dir is
    # <FETCHCONTENT_BASE_DIR>/<lowercased name>-build; the module defaults that base to
    # ${CMAKE_BINARY_DIR}/_deps, which we mirror in case FetchContent has not been included yet.
    set(_lightweight_stdexec_deps "${FETCHCONTENT_BASE_DIR}")
    if(NOT _lightweight_stdexec_deps)
        set(_lightweight_stdexec_deps "${CMAKE_BINARY_DIR}/_deps")
    endif()
    set(_lightweight_stdexec_bs "${_lightweight_stdexec_deps}/stdexec-build/execution.bs")
    if(NOT EXISTS "${_lightweight_stdexec_bs}")
        file(DOWNLOAD "https://raw.githubusercontent.com/cplusplus/sender-receiver/main/execution.bs"
             "${_lightweight_stdexec_bs}"
             TIMEOUT 30
             STATUS _lightweight_stdexec_bs_status)
        file(STRINGS "${_lightweight_stdexec_bs}" _lightweight_stdexec_bs_revision REGEX "Revision: [0-9]+")
        if(NOT _lightweight_stdexec_bs_revision)
            list(GET _lightweight_stdexec_bs_status 1 _lightweight_stdexec_bs_error)
            message(STATUS "stdexec: execution.bs unavailable (${_lightweight_stdexec_bs_error}); "
                           "seeding revision ${LIGHTWEIGHT_STDEXEC_BS_REVISION_FALLBACK}")
            file(WRITE "${_lightweight_stdexec_bs}" "Revision: ${LIGHTWEIGHT_STDEXEC_BS_REVISION_FALLBACK}\n")
        endif()
        unset(_lightweight_stdexec_bs_revision)
        unset(_lightweight_stdexec_bs_status)
        unset(_lightweight_stdexec_bs_error)
    endif()
    unset(_lightweight_stdexec_bs)
    unset(_lightweight_stdexec_deps)

    CPMAddPackage(
        NAME stdexec
        GITHUB_REPOSITORY NVIDIA/stdexec
        GIT_TAG ${LIGHTWEIGHT_STDEXEC_GIT_TAG}
        EXCLUDE_FROM_ALL YES
        SYSTEM YES
    )
endif()

# Treat stdexec's headers as SYSTEM includes for every consumer, on both resolution paths. On
# GCC/Clang this maps to -isystem and suppresses header-origin warnings under -Werror; on MSVC it
# maps to /external:I (see the /external:W0 mitigation on the Lightweight target). Idempotent if
# the includes are already SYSTEM.
if(TARGET STDEXEC::stdexec)
    get_target_property(_stdexec_aliased STDEXEC::stdexec ALIASED_TARGET)
    if(_stdexec_aliased)
        set(_stdexec_tgt ${_stdexec_aliased})
    else()
        set(_stdexec_tgt STDEXEC::stdexec)
    endif()
    get_target_property(_stdexec_incs ${_stdexec_tgt} INTERFACE_INCLUDE_DIRECTORIES)
    if(_stdexec_incs)
        set_property(TARGET ${_stdexec_tgt} APPEND PROPERTY
            INTERFACE_SYSTEM_INCLUDE_DIRECTORIES ${_stdexec_incs})
    endif()
    unset(_stdexec_incs)
    unset(_stdexec_tgt)
    unset(_stdexec_aliased)
endif()

# Single source of truth for "how to compile a TU that includes stdexec". Both the Lightweight
# library (its one stdexec-using TU, behind a pimpl) and the test target link this INTERFACE target
# instead of STDEXEC::stdexec directly, so the SYSTEM includes AND the compiler workarounds below
# live in exactly one place rather than being copy-pasted (and drifting) across CMakeLists files.
#
# The workarounds: stdexec's deep sender/coroutine templates trip a handful of -Werror / /WX
# diagnostics at the point of instantiation in our own TU, which -isystem / /external:I do NOT
# suppress (those only silence header-origin warnings). On `cl` stdexec also needs the conforming
# preprocessor, and /external:I is a no-op under /WX unless the external warning level is lowered.
add_library(lightweight_stdexec_compat INTERFACE)
target_link_libraries(lightweight_stdexec_compat INTERFACE STDEXEC::stdexec)
if(MSVC)
    # clang-cl has a conforming preprocessor by default and routes SYSTEM includes through /imsvc,
    # so it rejects both flags as unused under -Werror; apply them to the real `cl` driver only.
    if(NOT CLANG_CL)
        target_compile_options(lightweight_stdexec_compat INTERFACE /Zc:preprocessor)
        if(PEDANTIC_COMPILER AND PEDANTIC_COMPILER_WERROR)
            target_compile_options(lightweight_stdexec_compat INTERFACE /experimental:external /external:W0)
        endif()
    endif()
elseif(PEDANTIC_COMPILER AND PEDANTIC_COMPILER_WERROR)
    target_compile_options(lightweight_stdexec_compat INTERFACE
        -Wno-error=empty-body
        -Wno-error=missing-declarations
        $<$<CXX_COMPILER_ID:Clang>:-Wno-error=newline-eof>
        $<$<CXX_COMPILER_ID:Clang>:-Wno-error=macro-redefined>
    )
endif()

# Tracy profiler (optional). Prefer vcpkg (`vcpkg install lightweight[tracy]`),
# fall back to CPM for non-vcpkg builds.
if(LIGHTWEIGHT_ENABLE_TRACY)
    find_package(Tracy CONFIG QUIET)
    if(Tracy_FOUND)
        message(STATUS "Tracy profiler found via find_package")
    else()
        message(STATUS "Tracy not found via find_package - downloading via CPM")
        # Defaults only; a host project that configures Tracy itself keeps its settings.
        if(NOT DEFINED TRACY_ENABLE)
            set(TRACY_ENABLE ON CACHE BOOL "")
        endif()
        if(NOT DEFINED TRACY_ON_DEMAND)
            set(TRACY_ON_DEMAND ON CACHE BOOL "")
        endif()
        CPMAddPackage(
            NAME tracy
            GITHUB_REPOSITORY wolfpld/tracy
            GIT_TAG v0.13.1
            EXCLUDE_FROM_ALL YES
            SYSTEM YES
        )
    endif()
endif()

# libzip support. On Windows, prefer a vcpkg/system libzip (matches how reflection-cpp/stdexec are
# resolved above — find_package first, CPM fallback if not found) rather than the previous hard
# `find_package(libzip CONFIG REQUIRED)` in src/Lightweight/CMakeLists.txt, which failed any
# consumer whose vcpkg manifest didn't already happen to list libzip (#543). Non-Windows keeps its
# existing pkg-config-or-CPM path unchanged. Only the ODBC-only SqlBackup engine and tools use it, so a build
# without ODBC resolves no libzip.
if(WIN32 AND LIGHTWEIGHT_HAS_ODBC)
    find_package(libzip CONFIG QUIET)
    if(TARGET libzip::zip)
        message(STATUS "System/vcpkg libzip found via find_package")
        # vcpkg provides libzip::zip, create alias to match the CPM target name used elsewhere.
        add_library(zip ALIAS libzip::zip)
        # The installed package's config finds it again where its link interface names it (static, or modules).
        set(LIGHTWEIGHT_LIBZIP_FROM_PACKAGE ON)
    endif()
endif()

if(LIGHTWEIGHT_HAS_ODBC AND NOT TARGET zip)
    if(WIN32)
        message(STATUS "libzip not found via find_package, downloading via CPM...")
    else()
        find_package(PkgConfig QUIET)
        if(PKG_CONFIG_FOUND)
            pkg_check_modules(LIBZIP QUIET libzip)
        endif()
    endif()

    if(LIBZIP_FOUND)
        message(STATUS "System libzip found: ${LIBZIP_VERSION}")
        # Create an imported interface target for system libzip so all targets can use `zip` consistently
        add_library(zip INTERFACE IMPORTED GLOBAL)
        target_include_directories(zip INTERFACE ${LIBZIP_INCLUDE_DIRS})
        target_link_libraries(zip INTERFACE ${LIBZIP_LINK_LIBRARIES})
        target_link_options(zip INTERFACE ${LIBZIP_LDFLAGS})
        # The installed package's config creates the same `zip` target again where its link interface names it.
        set(LIGHTWEIGHT_LIBZIP_FROM_PKGCONFIG ON)
    else()
        if(NOT WIN32)
            message(STATUS "System libzip not found, downloading via CPM...")
        endif()
        # Build options - disable crypto/compression features we don't need
        set(LIBZIP_OPTIONS
            "BUILD_SHARED_LIBS OFF"
            "BUILD_DOC OFF"
            "BUILD_EXAMPLES OFF"
            "BUILD_REGRESS OFF"
            "BUILD_TOOLS OFF"
            "BUILD_OSSFUZZ OFF"
            "ENABLE_OPENSSL OFF"
            "ENABLE_COMMONCRYPTO OFF"
            "ENABLE_GNUTLS OFF"
            "ENABLE_MBEDTLS OFF"
            "ENABLE_WINDOWS_CRYPTO OFF"
            "ENABLE_ZSTD OFF"
            "ENABLE_LZMA OFF"
        )
        CPMAddPackage(
            NAME libzip
            GITHUB_REPOSITORY nih-at/libzip
            GIT_TAG v1.11.3
            EXCLUDE_FROM_ALL YES
            OPTIONS ${LIBZIP_OPTIONS}
        )
        # Note: CPM-built libzip already creates a `zip` target (libzip::zip is an alias to it)
    endif()
endif()

# SQLite for the native SQLite3 driver: searched, fetched and linked only when that driver is enabled.
if("SQLITE3" IN_LIST LIGHTWEIGHT_DRIVERS)
    include(LightweightSqlite3)
endif()

if(NOT WIN32 AND NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "Choose the build mode." FORCE)
    set_property(CACHE CMAKE_BUILD_TYPE PROPERTY STRINGS Debug Release MinSizeRel RelWithDebInfo)
endif()

if(DEFINED MSVC)
    add_definitions(-D_USE_MATH_DEFINES)
    add_definitions(-DNOMINMAX)
    # Lightweight's sources are UTF-8. Charset options a host project passes down through
    # add_subdirectory would clash with /utf-8 (cl D8016), so they do not apply to this tree.
    get_directory_property(_lightweightCompileOptions COMPILE_OPTIONS)
    list(FILTER _lightweightCompileOptions EXCLUDE REGEX "[-/](source-charset|execution-charset|utf-8)")
    set_directory_properties(PROPERTIES COMPILE_OPTIONS "${_lightweightCompileOptions}")
    unset(_lightweightCompileOptions)
    string(REGEX REPLACE "[-/](source-charset|execution-charset):[^ ]*|[-/]utf-8" "" CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS}")
    add_compile_options(/utf-8)
    add_compile_options(/nologo)
endif()

if(WIN32)
    # For Windows platform, we make sure that DLLs and EXEs are placed into the same directory.
    # Embedded, the host project's output directories win, and Lightweight's own default stays
    # a plain variable of this directory so it never lands in the host's cache.
    if(PROJECT_IS_TOP_LEVEL)
        set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/target CACHE STRING "")
        set(CMAKE_LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/target CACHE STRING "")
    else()
        if(NOT DEFINED CMAKE_RUNTIME_OUTPUT_DIRECTORY)
            set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${PROJECT_BINARY_DIR}/target)
        endif()
        if(NOT DEFINED CMAKE_LIBRARY_OUTPUT_DIRECTORY)
            set(CMAKE_LIBRARY_OUTPUT_DIRECTORY ${PROJECT_BINARY_DIR}/target)
        endif()
    endif()
endif()

enable_testing()

# Resolve Qt 6 for the optional migrations GUI before descending into tools.
# When LIGHTWEIGHT_BUILD_GUI=ON we auto-probe common install locations; if
# nothing is found we downgrade the option to OFF instead of failing the
# configure, so the rest of the project (library, dbtool, tests) still builds.
# Without ODBC there is no GUI to build (see LIGHTWEIGHT_HAS_ODBC), so nothing is probed.
if(LIGHTWEIGHT_BUILD_GUI AND LIGHTWEIGHT_HAS_ODBC)
    include(LightweightFindQt)
    lightweight_probe_qt6(
        MIN_VERSION 6.8.0
        REQUIRED_COMPONENTS Core Gui Qml Quick QuickControls2
        RESULT_VAR _LIGHTWEIGHT_QT6_PROBED
    )
    if(NOT _LIGHTWEIGHT_QT6_PROBED)
        message(WARNING
            "LIGHTWEIGHT_BUILD_GUI=ON but Qt 6 could not be auto-detected.\n"
            "Pass -DQt6_DIR=<path-to-qt>/lib/cmake/Qt6 or add the Qt prefix to "
            "CMAKE_PREFIX_PATH to enable the GUI. Disabling GUI build for now. "
            "See cmake/LightweightFindQt.cmake for the list of probed install locations."
        )
        set(LIGHTWEIGHT_BUILD_GUI OFF CACHE BOOL "" FORCE)
    endif()
    unset(_LIGHTWEIGHT_QT6_PROBED)
endif()

add_subdirectory(src/Lightweight)

# The tools and the GUI run on ODBC only (see LIGHTWEIGHT_HAS_ODBC).
if(LIGHTWEIGHT_BUILD_TOOLS AND LIGHTWEIGHT_HAS_ODBC)
    include(CoreCpp)
    add_subdirectory(src/tools)
endif()

if(LIGHTWEIGHT_BUILD_TESTS)
    add_subdirectory(src/tests)
endif()

if(LIGHTWEIGHT_BUILD_BENCHMARK)
    add_subdirectory(src/benchmark)
endif()

if(LIGHTWEIGHT_BUILD_EXAMPLES)
    add_subdirectory(src/examples)
endif()

if(LIGHTWEIGHT_BUILD_DOCUMENTATION)
    add_subdirectory(docs)
endif()

# Packaging (CPack: WIX on Windows, TGZ+DEB+RPM on Linux). Lives last so that
# every install(TARGETS ...) rule from the subdirectories above is in scope.
# Only relevant when Lightweight is the top-level project; when consumed via
# add_subdirectory the host project owns its own CPack configuration, and
# Lightweight's own CPACK_RESOURCE_FILE_* paths (rooted at ${CMAKE_SOURCE_DIR})
# would resolve into the host's tree.
if(PROJECT_IS_TOP_LEVEL)
    include(cmake/Packaging.cmake)
endif()
