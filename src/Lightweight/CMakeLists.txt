if(LIGHTWEIGHT_BUILD_SHARED)
    set(LIGHTWEIGHT_LIBRARY_TYPE SHARED)
else()
    set(LIGHTWEIGHT_LIBRARY_TYPE STATIC)
endif()

# DataMapper pool configuration
set(LIGHTWEIGHT_POOL_INITIAL_SIZE "4" CACHE STRING "Initial number of pre-created DataMappers in the global pool")
set(LIGHTWEIGHT_POOL_MAX_SIZE "16" CACHE STRING "Maximum pool size (used by BoundedWait and BoundedOverflow)")
set(LIGHTWEIGHT_POOL_GROWTH_STRATEGY "BoundedOverflow" CACHE STRING "Pool growth strategy: BoundedWait, BoundedOverflow, or UnboundedGrow")
set(LIGHTWEIGHT_POOL_VALIDATE_ON_BORROW "Yes" CACHE STRING "Check a pooled connection is still alive before handing it out: Yes or No")
set(LIGHTWEIGHT_POOL_MAX_IDLE_TIME_MS "0" CACHE STRING "Retire a pooled connection idle for longer than this many milliseconds (0 disables)")
set(LIGHTWEIGHT_POOL_MAX_LIFETIME_MS "0" CACHE STRING "Retire a pooled connection older than this many milliseconds (0 disables)")
set(LIGHTWEIGHT_POOL_PREPARED_STATEMENT_CACHE_CAPACITY "0" CACHE STRING "Prepared-statement cache capacity of each pooled connection (0 disables the cache)")

if(NOT WIN32)
    # pkg-config is also needed for libuuid below, independent of the driver set.
    find_package(PkgConfig REQUIRED)

    if(LIGHTWEIGHT_HAS_ODBC)
        # find unixODBC via pkg-config
        pkg_check_modules(ODBC REQUIRED odbc)
    endif()
endif()

# libzip (the `zip` target) is resolved once in the root CMakeLists.txt for every platform —
# find_package first (vcpkg/system), CPM fallback if not found (#543). Do not re-resolve it here.
# Like nlohmann_json below, it serves only the ODBC-only SqlBackup engine, so neither exists without ODBC.

if(LIGHTWEIGHT_HAS_ODBC AND NOT nlohmann_json_FOUND)
  message(STATUS "nlohmann_json not found, downloading via CPM")
  CPMAddPackage(
    NAME nlohmann_json
    GITHUB_REPOSITORY nlohmann/json
    VERSION 3.11.3
    EXCLUDE_FROM_ALL YES
  )
endif()

# What runs on ODBC alone, only when it is enabled (empty lists otherwise): the ODBC driver (with the ODBC-only
# members of SqlConnection and SqlStatement in SqlConnectionOdbc.cpp / SqlStatementOdbc.cpp, and the ODBC connect
# info in ConnectInfo.cpp), the SqlBackup engine, and the Zip/ wrapper only that engine uses. They keep their
# place in the lists below, so that the link order of an ODBC build stays as it was.
set(_lw_odbc_driver_headers)
set(_lw_odbc_driver_sources)
set(_lw_odbc_raw_column_headers)
set(_lw_sqlbackup_headers)
set(_lw_sqlbackup_sources)
set(_lw_zip_headers)
set(_lw_zip_sources)
if(LIGHTWEIGHT_HAS_ODBC)
    set(_lw_odbc_driver_headers
        Driver/Odbc/BoundOutputColumn.hpp
        Driver/Odbc/Catalog.hpp
        Driver/Odbc/Connection.hpp
        Driver/Odbc/Diagnostics.hpp
        Driver/Odbc/Handles.hpp
        Driver/Odbc/NativeColumnType.hpp
        Driver/Odbc/RowArrayCursor.hpp
        Driver/Odbc/SqlOdbcPrelude.hpp
        Driver/Odbc/SqlOdbcWide.hpp
        Driver/Odbc/SqlScopedTraceLogger.hpp
        Driver/Odbc/SqlServerTime2.hpp
        Driver/Odbc/Statement.hpp
        Driver/Odbc/ValueStorageLayout.hpp
    )
    set(_lw_odbc_driver_sources
        Driver/Odbc/Catalog.cpp
        Driver/Odbc/ConnectInfo.cpp
        Driver/Odbc/Connection.cpp
        Driver/Odbc/Diagnostics.cpp
        Driver/Odbc/RowArrayCursor.cpp
        Driver/Odbc/SqlConnectionOdbc.cpp
        Driver/Odbc/SqlStatementOdbc.cpp
        Driver/Odbc/Statement.cpp
    )
    set(_lw_odbc_raw_column_headers DataBinder/SqlRawColumn.hpp)
    set(_lw_sqlbackup_headers
        SqlBackup.hpp
        SqlBackup/ArchiveAdaption.hpp
        SqlBackup/Backup.hpp
        SqlBackup/Common.hpp
        SqlBackup/Restore.hpp
        SqlBackup/SqlBackupFormats.hpp
        SqlBackup/TableFilter.hpp
    )
    set(_lw_sqlbackup_sources
        SqlBackup/ArchiveAdaption.cpp
        SqlBackup/Backup.cpp
        SqlBackup/BatchManager.cpp
        SqlBackup/ChunkPlanner.cpp
        SqlBackup/Common.cpp
        SqlBackup/ConnectionPool.cpp
        SqlBackup/MsgPackChunkFormats.cpp
        SqlBackup/RawColumnSlice.cpp
        SqlBackup/Restore.cpp
        SqlBackup/RestoreFailureLog.cpp
        SqlBackup/RowIsolation.cpp
        SqlBackup/SqlBackup.cpp
        SqlBackup/TableFilter.cpp
        SqlBackup/WorkerChunkArchive.cpp
    )
    set(_lw_zip_headers
        Zip/ZipArchive.hpp
        Zip/ZipEntry.hpp
        Zip/ZipError.hpp
        Zip/ZipPath.hpp
    )
    set(_lw_zip_sources
        Zip/ZipArchive.cpp
        Zip/ZipEntry.cpp
    )
endif()

set(HEADER_FILES
    DataBinder/BasicStringBinder.hpp
    DataBinder/Core.hpp
    DataBinder/Int128.hpp
    DataBinder/Primitives.hpp
    DataBinder/SqlDate.hpp
    DataBinder/SqlDateTime.hpp
    DataBinder/SqlFixedString.hpp
    DataBinder/SqlGuid.hpp
    DataBinder/SqlNullValue.hpp
    DataBinder/SqlNumeric.hpp
    DataBinder/SqlText.hpp
    DataBinder/SqlTime.hpp
    DataBinder/SqlValueStorage.hpp
    DataBinder/SqlVariant.hpp
    DataBinder/StdOptional.hpp
    DataBinder/StdString.hpp
    DataBinder/StdStringView.hpp
    DataBinder/StringLiteral.hpp
    DataBinder/UnicodeConverter.hpp
    ${_lw_odbc_raw_column_headers}

    SqlQuery.hpp
    SqlQuery/Core.hpp
    SqlQuery/Delete.hpp
    SqlQuery/Insert.hpp
    SqlQuery/Migrate.hpp
    SqlQuery/MigrationPlan.hpp
    SqlQuery/Select.hpp
    SqlQuery/Update.hpp

    DataMapper/BelongsTo.hpp
    DataMapper/CompositeForeignKey.hpp
    DataMapper/DataMapper.hpp
    DataMapper/Error.hpp
    DataMapper/Pool.hpp
    DataMapper/Field.hpp
    DataMapper/HasMany.hpp
    DataMapper/HasManyThrough.hpp
    DataMapper/HasOneThrough.hpp
    DataMapper/QueryBuilders.hpp
    DataMapper/RelationLoadSource.hpp

    ${_lw_sqlbackup_headers}
    SqlBackup/Sha256.hpp

    ${_lw_zip_headers}

    Driver/Concept.hpp
    Driver/Dispatch.hpp
    Driver/DriverSet.hpp
    ${_lw_odbc_driver_headers}

    ImmortalInstance.hpp
    ProgressTask.hpp
    AsciiCase.hpp
    SqlTextScan.hpp
    SqlAdvisoryLock.hpp
    SqlBindingTypes.hpp
    SqlColumnText.hpp
    SqlConnectInfo.hpp
    SqlConnection.hpp
    SqlError.hpp
    SqlErrorDetection.hpp
    SqlLogger.hpp
    SqlStatistics.hpp
    SqlMigration.hpp
    SqlPreparedStatementCache.hpp
    SqlQueryFormatter.hpp
    SqlRetryClassifier.hpp
    SqlRetryPolicy.hpp
    SqlSchema.hpp
    SqlScopedLock.hpp
    SqlServerType.hpp
    SqlStatement.hpp
    SqliteDeclaredTypes.hpp
    TracyProfiler.hpp
)

set(SOURCE_FILES
    ColumnDefaults.cpp
    SchemaChangeSteps.cpp
    SchemaComparison.cpp
    DataBinder/Primitives.cpp
    DataBinder/SqlGuid.cpp
    DataBinder/SqlVariant.cpp
    DataBinder/UnicodeConverter.cpp

    DataMapper/DataMapper.cpp
    DataMapper/Pool.cpp

    Driver/Dispatch.cpp
    ${_lw_odbc_driver_sources}

    ${_lw_sqlbackup_sources}
    # In every build: migrations record content hashes through it (and SqlBackup/Sha256.hpp).
    SqlBackupRecord.cpp

    SqlConnectInfo.cpp
    SqlConnection.cpp
    SqlError.cpp
    SqlLogger.cpp
    SqlStatistics.cpp
    SqlMigration.cpp
    SqlPreparedStatementCache.cpp
    SqlQuery.cpp
    SqlQuery/Core.cpp
    SqlQuery/Migrate.cpp
    SqlQuery/MigrationPlan.cpp
    SqlQuery/MigrationPlanText.cpp
    SqlQuery/Select.cpp

    SqlQueryFormatter.cpp
    SqlRetryPolicy.cpp
    SqlScopedLock.cpp
    SqlSchema.cpp
    SqlServerDependentObjects.cpp
    PostgreSqlForeignKeys.cpp
    SqlStatement.cpp
    SqlTransaction.cpp
    Utils.cpp

    ${_lw_zip_sources}
)

# C++23 coroutine async API (Task, executors, async ODBC methods) — a first-class part of the library.
list(APPEND HEADER_FILES
    Async/Task.hpp
    Async/SyncWait.hpp
    Async/CancellationToken.hpp
    Async/Executor.hpp
    Async/detail/ExecutorQueues.hpp
    Async/ThreadPoolExecutor.hpp
    Async/StrandExecutor.hpp
    Async/ManualExecutor.hpp
    Async/Async.hpp
    Async/Backend.hpp
    Async/ThreadOffloadBackend.hpp
    Async/Fwd.hpp
    Async/AsyncSqlTransaction.hpp
    Async/DataMapperAsync.hpp
)
list(APPEND SOURCE_FILES
    Async/ThreadPoolExecutor.cpp
    Async/StrandExecutor.cpp
    Async/ManualExecutor.cpp
    Async/AsyncSqlTransaction.cpp
)

# The native SQLite3 driver, only when enabled. Its private Driver/Sqlite3/State.hpp (the one header
# besides its .cpp files that includes sqlite3.h) is never installed.
if("SQLITE3" IN_LIST LIGHTWEIGHT_DRIVERS)
    list(APPEND HEADER_FILES
        DataBinder/Sqlite3StringBinding.hpp
        Driver/Sqlite3/Connection.hpp
        Driver/Sqlite3/Diagnostics.hpp
        Driver/Sqlite3/Handles.hpp
        Driver/Sqlite3/State.hpp
        Driver/Sqlite3/Statement.hpp
    )
    list(APPEND SOURCE_FILES
        Driver/Sqlite3/Connection.cpp
        Driver/Sqlite3/Diagnostics.cpp
        Driver/Sqlite3/Handles.cpp
        Driver/Sqlite3/Statement.cpp
    )
endif()

add_library(Lightweight ${LIGHTWEIGHT_LIBRARY_TYPE})

add_library(Lightweight::Lightweight ALIAS Lightweight)
target_compile_features(Lightweight PUBLIC cxx_std_23)
target_sources(Lightweight PRIVATE ${SOURCE_FILES})
unset(_lw_odbc_driver_headers)
unset(_lw_odbc_driver_sources)
unset(_lw_odbc_raw_column_headers)
unset(_lw_sqlbackup_headers)
unset(_lw_sqlbackup_sources)
unset(_lw_zip_headers)
unset(_lw_zip_sources)

if(LIGHTWEIGHT_BUILD_MODULES)
    target_sources(Lightweight
        PUBLIC
            FILE_SET CXX_MODULES FILES
                Lightweight.cppm
    )
endif()

if(LIGHTWEIGHT_BUILD_SHARED)
    target_compile_definitions(Lightweight PRIVATE BUILD_LIGHTWEIGHT=1)
    target_compile_definitions(Lightweight PUBLIC LIGHTWEIGHT_SHARED=1)
    set_target_properties(Lightweight PROPERTIES CXX_VISIBILITY_PRESET hidden)
endif()

target_compile_definitions(Lightweight PUBLIC
    LIGHTWEIGHT_POOL_INITIAL_SIZE=${LIGHTWEIGHT_POOL_INITIAL_SIZE}
    LIGHTWEIGHT_POOL_MAX_SIZE=${LIGHTWEIGHT_POOL_MAX_SIZE}
    LIGHTWEIGHT_POOL_GROWTH_STRATEGY=${LIGHTWEIGHT_POOL_GROWTH_STRATEGY}
    LIGHTWEIGHT_POOL_VALIDATE_ON_BORROW=${LIGHTWEIGHT_POOL_VALIDATE_ON_BORROW}
    LIGHTWEIGHT_POOL_MAX_IDLE_TIME_MS=${LIGHTWEIGHT_POOL_MAX_IDLE_TIME_MS}
    LIGHTWEIGHT_POOL_MAX_LIFETIME_MS=${LIGHTWEIGHT_POOL_MAX_LIFETIME_MS}
    LIGHTWEIGHT_POOL_PREPARED_STATEMENT_CACHE_CAPACITY=${LIGHTWEIGHT_POOL_PREPARED_STATEMENT_CACHE_CAPACITY}
)

# One LIGHTWEIGHT_DRIVER_<NAME>=1 definition per enabled driver (validated in the root CMakeLists.txt).
foreach(_lw_driver IN LISTS LIGHTWEIGHT_DRIVERS)
    target_compile_definitions(Lightweight PUBLIC LIGHTWEIGHT_DRIVER_${_lw_driver}=1)
endforeach()
unset(_lw_driver)

add_library(LightweightTools STATIC)
add_library(Lightweight::Tools ALIAS LightweightTools)
target_compile_features(LightweightTools PUBLIC cxx_std_23)
target_sources(LightweightTools PRIVATE
    Tools/CxxModelPrinter.cpp
    Tools/CxxModelPrinter.hpp
)
target_link_libraries(LightweightTools PUBLIC Lightweight)

if(CLANG_TIDY_EXE)
    set_target_properties(Lightweight PROPERTIES CXX_CLANG_TIDY "${CLANG_TIDY_EXE};${LIGHTWEIGHT_CLANG_TIDY_HEADER_FILTER}")
    set_target_properties(LightweightTools PROPERTIES CXX_CLANG_TIDY "${CLANG_TIDY_EXE};${LIGHTWEIGHT_CLANG_TIDY_HEADER_FILTER}")
endif()

# Enable coverage instrumentation for library targets
enable_coverage_for_target(Lightweight)
enable_coverage_for_target(LightweightTools)

target_include_directories(Lightweight PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/..>
)

target_link_libraries(Lightweight PUBLIC reflection-cpp::reflection-cpp)
if(LIGHTWEIGHT_HAS_ODBC)
    # The SqlBackup engine's JSON metadata.
    target_link_libraries(Lightweight PRIVATE $<BUILD_INTERFACE:nlohmann_json::nlohmann_json>)
endif()

# stdexec (C++26 executors) backs the async layer's thread pool. Async/ThreadPoolExecutor.cpp is the
# only TU that includes the stdexec headers — the public headers stay stdexec-free via a pimpl — so
# stdexec is a BUILD-time-only, PRIVATE usage requirement. lightweight_stdexec_compat (root
# CMakeLists) carries the SYSTEM includes + compiler workarounds; the BUILD_INTERFACE genex keeps it
# out of the installed/exported interface (an installed Lightweight needs no stdexec).
target_link_libraries(Lightweight PRIVATE $<BUILD_INTERFACE:lightweight_stdexec_compat>)

# SQLite for the native SQLite3 driver (resolved by cmake/LightweightSqlite3.cmake). PRIVATE: no public
# header includes sqlite3.h, they forward-declare its two handle types.
if("SQLITE3" IN_LIST LIGHTWEIGHT_DRIVERS)
    target_link_libraries(Lightweight PRIVATE ${LIGHTWEIGHT_SQLITE3_TARGET})
endif()

if(LIGHTWEIGHT_ENABLE_TRACY)
    target_compile_definitions(Lightweight PUBLIC LIGHTWEIGHT_TRACY_ENABLED)
    target_link_libraries(Lightweight PUBLIC Tracy::TracyClient)
endif()

if(MSVC)
    if(PEDANTIC_COMPILER)
        set(_pedantic_flags /W4)
        if(PEDANTIC_COMPILER_WERROR)
            list(APPEND _pedantic_flags /WX)
        endif()
        target_compile_options(Lightweight PRIVATE ${_pedantic_flags})
        unset(_pedantic_flags)
    endif()
    # (stdexec's cl mitigations — /Zc:preprocessor and /external:W0 — are carried by
    # lightweight_stdexec_compat, linked above.)
    # When building Lightweight as a DLL on MSVC, classes that legitimately expose
    # STL members (`std::string`, `std::vector`, `std::filesystem::path`, …) or
    # derive from header-only interfaces trigger C4251 / C4275. Both warnings are
    # the standard "STL across the DLL boundary" noise — they don't indicate an
    # ABI bug because the producer and the consumer of the DLL share the same
    # MSVC runtime. Suppress them for both `cl` and `clang-cl`.
    if(LIGHTWEIGHT_BUILD_SHARED)
        target_compile_options(Lightweight PRIVATE /wd4251 /wd4275)
    endif()
    # clang-cl does not support /MP
    if(NOT CLANG_CL)
        target_compile_options(Lightweight PRIVATE /MP)
    endif()
    if(LIGHTWEIGHT_HAS_ODBC)
        target_link_libraries(Lightweight PUBLIC odbc32)
        # odbccp32 reads data-source profiles; its import library still references the legacy stdio symbols.
        target_link_libraries(Lightweight PRIVATE odbccp32 legacy_stdio_definitions)
        # Link libzip (zip target is created in root CMakeLists.txt), for the ODBC-only SqlBackup engine
        target_link_libraries(Lightweight PRIVATE zip)
    endif()
else()
    if(PEDANTIC_COMPILER)
        set(_pedantic_flags -Wall -Wextra -pedantic)
        if(PEDANTIC_COMPILER_WERROR)
            list(APPEND _pedantic_flags -Werror)
        endif()
        target_compile_options(Lightweight PRIVATE ${_pedantic_flags})
        unset(_pedantic_flags)
        # (stdexec's GCC/Clang -Wno-error demotions are carried by lightweight_stdexec_compat,
        # linked above.)
    endif()
    if(LIGHTWEIGHT_HAS_ODBC)
        target_compile_options(Lightweight PUBLIC ${ODBC_CFLAGS})
        target_link_libraries(Lightweight PUBLIC ${ODBC_LDFLAGS})
    endif()

    # libstdc++ (GCC >= 14, and Clang when configured with -stdlib=libstdc++) ships the experimental
    # runtime bits for <stacktrace>/std::print in a separate `stdc++exp` library that must be linked
    # explicitly. libc++ (the default for Clang on macOS) does not provide this library, so a blanket
    # "GNU or Clang" link breaks there with `ld: library 'stdc++exp' not found`. Probe for the library
    # instead of guessing from the compiler id, so it is linked exactly when it exists.
    include(CheckCXXSourceCompiles)
    set(CMAKE_REQUIRED_LIBRARIES_SAVED "${CMAKE_REQUIRED_LIBRARIES}")
    set(CMAKE_REQUIRED_LIBRARIES stdc++exp)
    check_cxx_source_compiles("int main() { return 0; }" LIGHTWEIGHT_HAVE_STDCXXEXP)
    set(CMAKE_REQUIRED_LIBRARIES "${CMAKE_REQUIRED_LIBRARIES_SAVED}")
    unset(CMAKE_REQUIRED_LIBRARIES_SAVED)
    if(LIGHTWEIGHT_HAVE_STDCXXEXP)
        target_link_libraries(Lightweight PUBLIC stdc++exp)
    endif()

    # Find library libuuid via pkg-config, and if available, link against it
    pkg_check_modules(UUID uuid)
    if(UUID_FOUND)
        target_link_libraries(Lightweight PUBLIC ${UUID_LDFLAGS})
    endif()

    if(LIGHTWEIGHT_HAS_ODBC)
        # Link libzip (zip target is created in root CMakeLists.txt), for the ODBC-only SqlBackup engine
        target_link_libraries(Lightweight PRIVATE zip)
    endif()
endif()

set_target_properties(Lightweight PROPERTIES
    EXPORT_NAME Lightweight
    OUTPUT_NAME Lightweight
    COMPILE_PDB_NAME Lightweight
    COMPILE_PDB_OUTPUT_DIRECTORY "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}" # The directory where the PDB file is generated
)
if(NOT WIN32)
    set_target_properties(Lightweight PROPERTIES POSITION_INDEPENDENT_CODE ON)
endif()

# We want to set version and soversion not on windows since linker does not like the version that we are using
if(NOT WIN32)
    set_target_properties(Lightweight PROPERTIES
        VERSION "${CMAKE_PROJECT_VERSION}"
        SOVERSION "${CMAKE_PROJECT_VERSION_MAJOR}"
    )
endif()

# ==================================================================================================

include(GNUInstallDirs) # Provides standard installation directory variables like CMAKE_INSTALL_LIBDIR

# install header files recursively; the SQLite3 driver's headers only when it is built, and never its
# private State.hpp, nor the private state headers of SqlStatement and SqlConnection. Without ODBC, none of
# what runs on ODBC alone: the ODBC driver, the SqlBackup engine (SqlBackup/ and the top-level SqlBackup.hpp),
# Zip/ and DataBinder/SqlRawColumn.hpp; of SqlBackup/ only Sha256.hpp, which migrations use, is installed below.
# The excludes are paths relative to this directory, so a checkout below a folder of the same name (Zip, SqlBackup)
# still installs its headers; an excluded directory is matched itself too, so no empty directory is installed.
set(_lightweight_header_exclude "Sql(Statement|Connection)Data[.]hpp$")
if("SQLITE3" IN_LIST LIGHTWEIGHT_DRIVERS)
    string(APPEND _lightweight_header_exclude "|Driver/Sqlite3/State[.]hpp$")
else()
    string(APPEND _lightweight_header_exclude "|Driver/Sqlite3(/|$)")
endif()
if(NOT LIGHTWEIGHT_HAS_ODBC)
    string(APPEND _lightweight_header_exclude
        "|Driver/Odbc(/|$)|SqlBackup(/|$)|SqlBackup[.]hpp$|Zip(/|$)|DataBinder/SqlRawColumn[.]hpp$")
endif()
# This directory as a regular expression: every character that has a meaning there escaped.
string(REGEX REPLACE "([][+.*()^$?|\\\\{}])" "\\\\\\1" _lightweight_header_root "${CMAKE_CURRENT_SOURCE_DIR}")
install(
    DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/Lightweight
    COMPONENT Development
    FILES_MATCHING
        PATTERN "*.hpp"
        REGEX "^${_lightweight_header_root}/(${_lightweight_header_exclude})" EXCLUDE
)
unset(_lightweight_header_root)
unset(_lightweight_header_exclude)
if(NOT LIGHTWEIGHT_HAS_ODBC)
    install(
        FILES ${CMAKE_CURRENT_SOURCE_DIR}/SqlBackup/Sha256.hpp
        DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/Lightweight/SqlBackup
        COMPONENT Development
    )
endif()

install(TARGETS Lightweight
    EXPORT Lightweight-targets
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}     COMPONENT Runtime      # For DLLs on Windows
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}     COMPONENT Runtime      # For shared libs (.so) and Linux DT_SONAME links
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}     COMPONENT Development  # Static libs / Windows import libs
    INCLUDES DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
    FILE_SET CXX_MODULES DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/Lightweight COMPONENT Development
)

# A shared Windows build carries the DLLs the library itself loads (SQLite, libzip and what they need) in its Runtime
# component, so that an installed Lightweight.dll loads without the build tree or a package manager, in every driver
# set. The tools' runtime sets (src/tools) do not stand in for it: they hold what the tools load themselves, and not,
# for example, the sqlite3.dll of a build with both drivers; a DLL in both is copied to the same file twice.
# - Windows API stubs (api-ms-*, ext-ms-*) are never redistributable, and anything resolved to a system32 path
#   (kernel32, odbc32, the VC++ runtime) is the system's.
# - The DLLs are searched next to the library (where the build puts the DLLs it builds, and vcpkg copies its own next to
#   the executables), in vcpkg's installed tree, and in the bin directory of every CMAKE_PREFIX_PATH entry: on Windows
#   the search does not look at PATH.
# - An import found nowhere is reported as a warning naming it, and the install goes on: the DLL is then the
#   application's to ship, as it was before this set existed (install(RUNTIME_DEPENDENCY_SET) would fail the install).
# Off under a package manager that installs those DLLs from their own packages
# (LIGHTWEIGHT_INSTALL_RUNTIME_DEPENDENCIES).
if(WIN32 AND LIGHTWEIGHT_BUILD_SHARED AND LIGHTWEIGHT_INSTALL_RUNTIME_DEPENDENCIES)
    set(_lightweight_runtime_dirs "$<TARGET_FILE_DIR:Lightweight>")
    if(DEFINED VCPKG_INSTALLED_DIR AND DEFINED VCPKG_TARGET_TRIPLET)
        list(APPEND _lightweight_runtime_dirs
            "${VCPKG_INSTALLED_DIR}/${VCPKG_TARGET_TRIPLET}$<$<CONFIG:Debug>:/debug>/bin")
    endif()
    foreach(_lightweight_prefix IN LISTS CMAKE_PREFIX_PATH)
        if(IS_DIRECTORY "${_lightweight_prefix}/bin")
            list(APPEND _lightweight_runtime_dirs "${_lightweight_prefix}/bin")
        endif()
    endforeach()
    unset(_lightweight_prefix)
    list(TRANSFORM _lightweight_runtime_dirs PREPEND "[==[")
    list(TRANSFORM _lightweight_runtime_dirs APPEND "]==]")
    list(JOIN _lightweight_runtime_dirs " " LIGHTWEIGHT_RUNTIME_DIRS)
    set(LIGHTWEIGHT_RUNTIME_BINDIR "${CMAKE_INSTALL_BINDIR}")
    string(CONFIGURE [=[
cmake_policy(PUSH)
if(POLICY CMP0207)
    cmake_policy(SET CMP0207 NEW) # paths are normalized (forward slashes) before the regular expressions see them
endif()
file(GET_RUNTIME_DEPENDENCIES
    LIBRARIES [==[$<TARGET_FILE:Lightweight>]==]
    RESOLVED_DEPENDENCIES_VAR _lightweight_resolved
    UNRESOLVED_DEPENDENCIES_VAR _lightweight_unresolved
    PRE_EXCLUDE_REGEXES "api-ms-.*" "ext-ms-.*"
    POST_EXCLUDE_REGEXES ".*[Ss]ystem32[/\\].*\\.dll"
    DIRECTORIES @LIGHTWEIGHT_RUNTIME_DIRS@
)
foreach(_lightweight_dll IN LISTS _lightweight_unresolved)
    message(WARNING "Lightweight: ${_lightweight_dll}, which Lightweight.dll loads, was not found; it is not installed")
endforeach()
if(_lightweight_resolved)
    file(INSTALL DESTINATION "${CMAKE_INSTALL_PREFIX}/@LIGHTWEIGHT_RUNTIME_BINDIR@" TYPE SHARED_LIBRARY
         FILES ${_lightweight_resolved})
endif()
cmake_policy(POP)
]=] _lightweight_runtime_code @ONLY)
    install(CODE "${_lightweight_runtime_code}" COMPONENT Runtime)
    unset(_lightweight_runtime_code)
    unset(_lightweight_runtime_dirs)
    unset(LIGHTWEIGHT_RUNTIME_DIRS)
    unset(LIGHTWEIGHT_RUNTIME_BINDIR)
endif()

# Only install the PDB file for Debug and RelWithDebInfo configurations on Windows platform.
# TARGET_PDB_FILE is only valid for targets with a linker-created artifact (a DLL/EXE) — a static
# .lib has no PDB of its own, and the generator expression fails at *generate* time (not install
# time) as soon as Lightweight is configured as a static library (#544).
if(WIN32 AND LIGHTWEIGHT_BUILD_SHARED)
    install(FILES $<TARGET_PDB_FILE:Lightweight>
        DESTINATION ${CMAKE_INSTALL_BINDIR}
        CONFIGURATIONS Debug RelWithDebInfo
        COMPONENT DebugSymbols
        OPTIONAL
    )
endif()

include(CMakePackageConfigHelpers)

write_basic_package_version_file(
    "${CMAKE_CURRENT_BINARY_DIR}/LightweightConfigVersion.cmake"
    VERSION ${CMAKE_PROJECT_VERSION}
    COMPATIBILITY AnyNewerVersion
)

configure_package_config_file(
    "${PROJECT_SOURCE_DIR}/cmake/Lightweight-config.cmake.in"
    "${CMAKE_CURRENT_BINARY_DIR}/LightweightConfig.cmake"
    INSTALL_DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/Lightweight" # Standard location
    PATH_VARS CMAKE_INSTALL_INCLUDEDIR CMAKE_INSTALL_LIBDIR # Variables to make absolute in config file
)

install(
    FILES
        "${CMAKE_CURRENT_BINARY_DIR}/LightweightConfig.cmake"
        "${CMAKE_CURRENT_BINARY_DIR}/LightweightConfigVersion.cmake"
    DESTINATION
        "${CMAKE_INSTALL_LIBDIR}/cmake/Lightweight"
    COMPONENT Development
)

# With modules, the export also describes Lightweight.cppm, so that a consumer can build the module and import it.
set(_lightweight_cxx_modules_directory)
if(LIGHTWEIGHT_BUILD_MODULES)
    set(_lightweight_cxx_modules_directory CXX_MODULES_DIRECTORY cxx-modules)
endif()
install(
    EXPORT Lightweight-targets # Must match the EXPORT name used in install(TARGETS)
    DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/Lightweight"
    NAMESPACE Lightweight::
    ${_lightweight_cxx_modules_directory}
    COMPONENT Development
)
unset(_lightweight_cxx_modules_directory)

# Note: include(CPack) is invoked from cmake/Packaging.cmake at the top level.
