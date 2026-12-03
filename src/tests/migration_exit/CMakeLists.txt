# Exit-time regression test for #649: a process that applied migrations must exit cleanly.
add_executable(MigrationExitTest MigrationExit.cpp)
target_link_libraries(MigrationExitTest PRIVATE Lightweight)
# Header-only NoErrorDialogs.hpp; nothing else from tools_shared is linked.
target_include_directories(MigrationExitTest PRIVATE ${PROJECT_SOURCE_DIR}/src/tools/shared)

# Through the SQLite ODBC driver where ODBC is built, else on the native SQLite3 driver.
if(LIGHTWEIGHT_HAS_ODBC)
    set(_migration_exit_database "DRIVER=${SQLITE_DRIVER_NAME};Database=test_migration_exit.db")
else()
    set(_migration_exit_database "sqlite3:test_migration_exit.db")
endif()
add_test(NAME MigrationExitTest
    COMMAND MigrationExitTest "${_migration_exit_database}"
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
)
