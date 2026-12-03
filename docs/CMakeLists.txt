find_package(Doxygen REQUIRED)
message(STATUS "Doxygen found: ${DOXYGEN_EXECUTABLE}")

  FetchContent_Declare(
    doxygen-awesome-css
    GIT_REPOSITORY https://github.com/jothepro/doxygen-awesome-css.git
    GIT_TAG        v2.3.4
  )

  FetchContent_MakeAvailable(doxygen-awesome-css)

  # Halide-specific Doxygen options
  set(DOXYGEN_ALPHABETICAL_INDEX NO)
  set(DOXYGEN_BUILTIN_STL_SUPPORT YES)
  set(DOXYGEN_CASE_SENSE_NAMES NO)
  set(DOXYGEN_CLASS_DIAGRAMS NO)
  set(DOXYGEN_EXCLUDE bin
      "${PROJECT_SOURCE_DIR}/src/tests"
      "${PROJECT_SOURCE_DIR}/src/tools"
      "${PROJECT_SOURCE_DIR}/src/Lightweight/tui"
      # Private headers: the state behind SqlStatement / SqlConnection, included only by the library's own
      # sources and not installed.
      "${PROJECT_SOURCE_DIR}/src/Lightweight/SqlStatementData.hpp"
      "${PROJECT_SOURCE_DIR}/src/Lightweight/SqlConnectionData.hpp")
  set(DOXYGEN_EXTRACT_ALL NO)
  set(DOXYGEN_EXTRACT_LOCAL_CLASSES NO)
  set(DOXYGEN_FILE_PATTERNS *.hpp)
  set(DOXYGEN_GENERATE_TREEVIEW YES)
  set(DOXYGEN_HIDE_UNDOC_CLASSES YES)
  set(DOXYGEN_HIDE_FRIEND_COMPOUNDS YES)
  set(DOXYGEN_HIDE_IN_BODY_DOCS YES)
  set(DOXYGEN_MARKDOWN_ID_STYLE GITHUB)
  set(DOXYGEN_QT_AUTOBRIEF YES)
  set(DOXYGEN_QUIET YES)
  set(DOXYGEN_RECURSIVE YES)
  set(DOXYGEN_REFERENCED_BY_RELATION YES)
  set(DOXYGEN_REFERENCES_RELATION YES)
  set(DOXYGEN_SORT_BY_SCOPE_NAME YES)
  set(DOXYGEN_SORT_MEMBER_DOCS NO)
  set(DOXYGEN_SOURCE_BROWSER YES)
  set(DOXYGEN_STRIP_CODE_COMMENTS NO)
  set(DOXYGEN_USE_MDFILE_AS_MAINPAGE "${PROJECT_SOURCE_DIR}/README.md")
  set(DOXYGEN_HTML_EXTRA_STYLESHEET "${CMAKE_BINARY_DIR}/_deps/doxygen-awesome-css-src/doxygen-awesome.css")
  set(DOXYGEN_OUTPUT_DIRECTORY "${PROJECT_SOURCE_DIR}")
  set(DOXYGEN_EXCLUDE_SYMBOLS "detail,detail::*,std,std::*,benchmark,test")
  set(DOXYGEN_CASE_SENSE_NAMES YES)
  set(DOXYGEN_CREATE_SUBDIRS YES)

  # Document the API of both drivers, whichever LIGHTWEIGHT_DRIVERS this build has: the driver-fenced
  # declarations (#if defined(LIGHTWEIGHT_DRIVER_<NAME>)) are all visible to Doxygen.
  set(DOXYGEN_PREDEFINED LIGHTWEIGHT_DRIVER_ODBC=1 LIGHTWEIGHT_DRIVER_SQLITE3=1)

  if(LIGHTWEIGHT_DOCS_WARN_AS_ERROR)
    set(DOXYGEN_WARN_AS_ERROR "FAIL_ON_WARNINGS")
  endif()

  # TODO: get include paths correct, e.g. <Lightweight/SqlConnection.hpp> rather than <SqlConnection.hpp>
  set(DOXYGEN_FULL_PATH_NAMES YES)
  set(DOXYGEN_STRIP_FROM_PATH "${PROJECT_SOURCE_DIR}/src")

  set(DOCS_SOURCES
    "${PROJECT_SOURCE_DIR}/src"
    "${PROJECT_SOURCE_DIR}/README.md"
    "${PROJECT_SOURCE_DIR}/docs/how-to.md"
    "${PROJECT_SOURCE_DIR}/docs/usage.md"
    "${PROJECT_SOURCE_DIR}/docs/drivers.md"
    "${PROJECT_SOURCE_DIR}/docs/sqlquery.md"
    "${PROJECT_SOURCE_DIR}/docs/sql-to-lightweight.md"
    "${PROJECT_SOURCE_DIR}/docs/best-practices.md"
    "${PROJECT_SOURCE_DIR}/docs/data-binder.md"
    "${PROJECT_SOURCE_DIR}/docs/sql-backup.md"
    "${PROJECT_SOURCE_DIR}/docs/sql-backup-format.md"
    "${PROJECT_SOURCE_DIR}/docs/dbtool.md"
    "${PROJECT_SOURCE_DIR}/docs/profiles-library.md"
    "${PROJECT_SOURCE_DIR}/docs/sql-migrations.md"
    "${PROJECT_SOURCE_DIR}/docs/async.md"
    "${PROJECT_SOURCE_DIR}/docs/connection-pool.md"
    "${PROJECT_SOURCE_DIR}/docs/logging.md"
    "${PROJECT_SOURCE_DIR}/docs/statistics.md"
    "${PROJECT_SOURCE_DIR}/docs/schema-introspection.md"
    "${PROJECT_SOURCE_DIR}/docs/composite-keys-design.md"
    "${PROJECT_SOURCE_DIR}/docs/ddl2cpp-relation-generation.md"
  )
  doxygen_add_docs(doc
    ${DOCS_SOURCES}
    ALL
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
    COMMENT "Generate HTML documentation"
  )
