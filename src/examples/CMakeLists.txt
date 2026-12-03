# The Chinook example runs on ODBC only (see LIGHTWEIGHT_HAS_ODBC); todo runs in every build.
if(LIGHTWEIGHT_HAS_ODBC)
    add_subdirectory(test_chinook)
endif()
add_subdirectory(todo)
