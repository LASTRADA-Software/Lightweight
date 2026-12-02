# SPDX-License-Identifier: Apache-2.0
#
# SQLite for the native SQLite3 driver (LIGHTWEIGHT_DRIVERS contains SQLITE3). Included from the root
# CMakeLists.txt only then: an ODBC-only build neither searches, fetches nor links SQLite here.
#
# Resolution follows the other dependencies: find_package first (a system package, or vcpkg's
# `sqlite3-driver` feature on Windows), CPM fallback otherwise. The fallback builds the official
# amalgamation as a static, position-independent library with hidden symbol visibility, so that in a
# shared Linux build its sqlite3_* symbols are not exported from libLightweight and cannot interpose
# with the copy an ODBC SQLite driver loaded into the same process uses.
#
# Produces LIGHTWEIGHT_SQLITE3_TARGET: the target src/Lightweight links PRIVATE; and LIGHTWEIGHT_SQLITE3_SHARED: whether
# that SQLite is a shared library an application can share (exported as Lightweight_SQLITE3_SHARED).

set(LIGHTWEIGHT_SQLITE3_MIN_VERSION 3.37.0)

# Set below when the SQLite found is known to be a shared library an application can share; the bundled fallback
# never is.
set(LIGHTWEIGHT_SQLITE3_SHARED OFF)

find_package(SQLite3 ${LIGHTWEIGHT_SQLITE3_MIN_VERSION} QUIET)

if(SQLite3_FOUND)
    message(STATUS "SQLite ${SQLite3_VERSION} found via find_package (SQLite3 driver)")
    # CMake 4.3 renamed the imported target to SQLite3::SQLite3 and deprecated SQLite::SQLite3;
    # older CMake (and vcpkg's wrapper) provide SQLite::SQLite3 only.
    if(TARGET SQLite3::SQLite3)
        set(LIGHTWEIGHT_SQLITE3_TARGET SQLite3::SQLite3)
    else()
        set(LIGHTWEIGHT_SQLITE3_TARGET SQLite::SQLite3)
    endif()
    set(LIGHTWEIGHT_SQLITE3_FROM_PACKAGE ON)
    # Whether that package is a shared library, which an application linking it too shares with Lightweight. Decided
    # from the library that was found, never from a name: a wrong ON is the unsafe answer. On Windows the found
    # sqlite3.lib must be vcpkg's, in a triplet that installed sqlite3.dll (a .lib alone does not tell an import library
    # from a static one); elsewhere the found file itself must be a .so/.dylib (vcpkg's default Linux/macOS triplets
    # give a static .a). Anything else stays OFF: not known to be shared.
    if(WIN32)
        if(DEFINED VCPKG_INSTALLED_DIR AND DEFINED VCPKG_TARGET_TRIPLET
           AND EXISTS "${VCPKG_INSTALLED_DIR}/${VCPKG_TARGET_TRIPLET}/bin/sqlite3.dll")
            set(_lw_vcpkg_triplet_dir "${VCPKG_INSTALLED_DIR}/${VCPKG_TARGET_TRIPLET}")
            cmake_path(IS_PREFIX _lw_vcpkg_triplet_dir "${SQLite3_LIBRARY}" NORMALIZE _lw_sqlite3_from_triplet)
            if(_lw_sqlite3_from_triplet)
                set(LIGHTWEIGHT_SQLITE3_SHARED ON)
            endif()
            unset(_lw_vcpkg_triplet_dir)
            unset(_lw_sqlite3_from_triplet)
        endif()
    else()
        get_filename_component(_lw_sqlite3_library_name "${SQLite3_LIBRARY}" NAME)
        if(_lw_sqlite3_library_name MATCHES "\\.(so|dylib)(\\.[0-9.]*)?$")
            set(LIGHTWEIGHT_SQLITE3_SHARED ON)
        endif()
        unset(_lw_sqlite3_library_name)
    endif()
else()
    message(STATUS "SQLite >= ${LIGHTWEIGHT_SQLITE3_MIN_VERSION} not found via find_package, "
                   "downloading the 3.50.4 amalgamation via CPM (SQLite3 driver)")
    CPMAddPackage(
        NAME sqlite3_amalgamation
        URL https://www.sqlite.org/2025/sqlite-amalgamation-3500400.zip
        URL_HASH SHA256=1d3049dd0f830a025a53105fc79fd2ab9431aea99e137809d064d8ee8356b032
        DOWNLOAD_ONLY YES
    )
    # project() enables C++ only; the amalgamation is C.
    enable_language(C)
    add_library(lightweight_sqlite3 STATIC "${sqlite3_amalgamation_SOURCE_DIR}/sqlite3.c")
    target_include_directories(lightweight_sqlite3 SYSTEM PUBLIC
        $<BUILD_INTERFACE:${sqlite3_amalgamation_SOURCE_DIR}>
    )
    set_target_properties(lightweight_sqlite3 PROPERTIES
        POSITION_INDEPENDENT_CODE ON
        C_VISIBILITY_PRESET hidden
    )
    if(NOT WIN32)
        find_package(Threads REQUIRED)
        target_link_libraries(lightweight_sqlite3 PUBLIC Threads::Threads ${CMAKE_DL_LIBS})
    endif()
    add_library(SQLite::SQLite3 ALIAS lightweight_sqlite3)
    set(LIGHTWEIGHT_SQLITE3_TARGET SQLite::SQLite3)
    set(LIGHTWEIGHT_SQLITE3_FROM_PACKAGE OFF)
    # A static Lightweight carries its PRIVATE link dependencies into its exported link interface, and one built
    # with modules exports them as the link libraries of its module, so the installed package must then ship the
    # fallback library alongside it.
    if(NOT LIGHTWEIGHT_BUILD_SHARED OR LIGHTWEIGHT_BUILD_MODULES)
        install(TARGETS lightweight_sqlite3
            EXPORT Lightweight-targets
            ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR} COMPONENT Development
        )
    endif()
endif()

# The driver calls SQLite's UTF-16 API (sqlite3_bind_text64 with SQLITE_UTF16, sqlite3_column_text16),
# sqlite3_column_decltype and sqlite3_expanded_sql. A SQLite built with SQLITE_OMIT_UTF16, SQLITE_OMIT_DECLTYPE or
# SQLITE_OMIT_TRACE still declares them, so such a package would only fail when Lightweight is linked, without saying
# why: check it here, by linking a program that calls them. The CPM fallback is built with none of these
# options.
if(LIGHTWEIGHT_SQLITE3_FROM_PACKAGE)
    include(CheckCXXSourceCompiles)
    include(CMakePushCheckState)
    cmake_push_check_state(RESET)
    set(CMAKE_REQUIRED_LIBRARIES ${LIGHTWEIGHT_SQLITE3_TARGET})
    set(CMAKE_REQUIRED_QUIET ON)
    check_cxx_source_compiles([[
#include <sqlite3.h>
int main(int argc, char** /*argv*/)
{
    // Never true: the calls only have to link. Plain calls, no casts, so that warnings-as-errors flags in
    // CMAKE_CXX_FLAGS (-Wpedantic, -Wcast-function-type) cannot fail the probe for a reason of its own.
    if (argc < 0)
    {
        sqlite3_stmt* stmt = nullptr;
        (void) sqlite3_column_decltype(stmt, 0);
        (void) sqlite3_column_text16(stmt, 0);
        (void) sqlite3_column_bytes16(stmt, 0);
        (void) sqlite3_bind_text64(stmt, 1, "", 0, nullptr, SQLITE_UTF16);
        sqlite3_free(sqlite3_expanded_sql(stmt));
    }
    return 0;
}]] LIGHTWEIGHT_SQLITE3_HAS_REQUIRED_API)
    cmake_pop_check_state()
    if(NOT LIGHTWEIGHT_SQLITE3_HAS_REQUIRED_API)
        message(FATAL_ERROR
            "The SQLite ${SQLite3_VERSION} package found lacks functions the SQLite3 driver calls "
            "(sqlite3_column_decltype, sqlite3_column_text16 / sqlite3_column_bytes16, sqlite3_bind_text64, "
            "sqlite3_expanded_sql): it was built with SQLITE_OMIT_DECLTYPE, SQLITE_OMIT_UTF16 or SQLITE_OMIT_TRACE. "
            "Use a SQLite built without them, or let CMake fetch one (make find_package(SQLite3) fail, e.g. "
            "-DCMAKE_DISABLE_FIND_PACKAGE_SQLite3=ON).")
    endif()
endif()
