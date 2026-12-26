add_library(dbtool_lib STATIC
    BackupDiff.cpp
    BackupDiff.hpp
    BackupRequirementReport.cpp
    BackupRequirementReport.hpp
    CommandAccess.cpp
    CommandAccess.hpp
    MigrationSource.cpp
    MigrationSource.hpp
    NewMigration.cpp
    NewMigration.hpp
    ProgressText.cpp
    ProgressText.hpp
    SchemaDiffReport.cpp
    SchemaDiffReport.hpp
    StandardProgressManager.cpp
    StandardProgressManager.hpp
    TaskProgressRenderer.cpp
    TaskProgressRenderer.hpp
    TextColumns.cpp
    TextColumns.hpp
    UnicodeUpgradeReport.cpp
    UnicodeUpgradeReport.hpp
)

# BackupDiff reads zip archives directly, so dbtool_lib needs libzip. Kept PUBLIC so both the
# dbtool executable and the test target (which links dbtool_lib) resolve the dependency. The `zip`
# target itself is resolved once in the root CMakeLists.txt for every platform (find_package first,
# CPM fallback if not found — #543); re-resolving libzip here would hard-fail a CPM-fallback build.
target_link_libraries(dbtool_lib PUBLIC Lightweight tools_shared zip)

# StandardProgressManager draws through core-cpp's terminal output (cmake/CoreCpp.cmake). PRIVATE:
# its header names no core-cpp type, so neither the tests nor dbtool see core-cpp through it.
target_link_libraries(dbtool_lib PRIVATE core::tui_output)

add_executable(dbtool main.cpp)
target_link_libraries(dbtool PRIVATE dbtool_lib core::tui_output)

install(TARGETS dbtool
    RUNTIME_DEPENDENCY_SET dbtool_deps
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR} COMPONENT Runtime
)

# Collect transitive DLLs for the Windows MSI: Lightweight.dll, libzip,
# yaml-cpp, zlib, bz2, icu, and the VC++ runtime. PRE_EXCLUDE filters Windows
# API stubs that are never redistributable; POST_EXCLUDE drops anything that
# resolved to a system32 path (kernel32, ole32, etc.). Off under a package
# manager that installs those DLLs from their own packages: vcpkg refuses a file
# owned by two ports, so bundling them here aborts the install step.
if(WIN32 AND LIGHTWEIGHT_INSTALL_RUNTIME_DEPENDENCIES)
    install(RUNTIME_DEPENDENCY_SET dbtool_deps
        PRE_EXCLUDE_REGEXES  "api-ms-.*" "ext-ms-.*"
        POST_EXCLUDE_REGEXES ".*[Ss]ystem32[/\\\\].*\\.dll"
        DIRECTORIES "$<TARGET_FILE_DIR:dbtool>"
        DESTINATION ${CMAKE_INSTALL_BINDIR}
        COMPONENT Runtime
    )
endif()

# Enable coverage instrumentation
enable_coverage_for_target(dbtool_lib)
enable_coverage_for_target(dbtool)

if(WIN32)
    target_link_libraries(dbtool PRIVATE shell32) # CommandLineToArgvW
endif()
