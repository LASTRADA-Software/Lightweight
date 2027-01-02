# stdexec is now a mandatory PUBLIC dependency of the Lightweight library (resolved in the root
# CMakeLists.txt via find_package/CPM), so it arrives transitively through Lightweight::Lightweight.
# The async tests build unconditionally.
find_package(Catch2 REQUIRED)

add_executable(LightweightTest)
target_compile_features(LightweightTest PUBLIC cxx_std_23)
target_compile_definitions(LightweightTest PRIVATE BUILD_TESTS)

# The `zip` target is resolved once in the root CMakeLists.txt for every platform (find_package
# first, CPM fallback if not found — #543); re-resolving libzip here would hard-fail a build that
# reached the target only via the CPM fallback.
set(TEST_LIBRARIES Catch2::Catch2 Lightweight::Lightweight Lightweight::Tools yaml-cpp::yaml-cpp)
# The SqlBackup engine and Zip are built with ODBC only (LIGHTWEIGHT_HAS_ODBC), and so are their tests
# (ODBC_ONLY_TEST_SOURCES below).
if(LIGHTWEIGHT_HAS_ODBC)
    list(APPEND TEST_LIBRARIES zip nlohmann_json::nlohmann_json)
endif()
# The tools and the profiles library are built with ODBC only, too, and can be switched off; their tests
# (TOOLS_ONLY_TEST_SOURCES below) go with them.
if(LIGHTWEIGHT_BUILD_TOOLS AND LIGHTWEIGHT_HAS_ODBC)
    set(LIGHTWEIGHT_TEST_TOOLS ON)
    list(APPEND TEST_LIBRARIES dbtool_lib Lightweight::Profiles)
else()
    set(LIGHTWEIGHT_TEST_TOOLS OFF)
endif()
if(MSVC)
    # clang-cl does not support /MP
    if(NOT CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
        target_compile_options(Lightweight PRIVATE /MP)
    endif()
elseif(LIGHTWEIGHT_HAS_ODBC)
    set(TEST_LIBRARIES ${TEST_LIBRARIES} odbc) # FIXME: should be PkgConfig::ODBC in Lightweight target already
endif()

target_link_libraries(LightweightTest PRIVATE ${TEST_LIBRARIES})
if(WIN32 AND LIGHTWEIGHT_HAS_ODBC)
    # NarrowTextCodePageTests.cpp adds and removes user data sources.
    target_link_libraries(LightweightTest PRIVATE odbccp32 legacy_stdio_definitions)
endif()
if(LIGHTWEIGHT_TEST_TOOLS)
    # ProfilesLibraryTests.cpp exercises the private detail::Guarded helper directly.
    target_include_directories(LightweightTest PRIVATE ${PROJECT_SOURCE_DIR}/src/tools)
endif()
# The header-only NoErrorDialogs.hpp, in every build; nothing from tools_shared is linked for it.
target_include_directories(LightweightTest PRIVATE ${PROJECT_SOURCE_DIR}/src/tools/shared)

# AsynchronousTests.cpp includes stdexec headers directly. Link the shared compat target (root
# CMakeLists) so its SYSTEM includes, /Zc:preprocessor, /external:W0 and -Wno-error demotions apply
# here too — Lightweight links stdexec PRIVATE, so it no longer arrives transitively. Harmless for
# the stdexec-free test TUs.
target_link_libraries(LightweightTest PRIVATE lightweight_stdexec_compat)

if(MSVC)
    target_compile_options(LightweightTest PRIVATE /bigobj)
endif()

set(SOURCE_FILES
    BackupRecordingTests.cpp
    BackupRequirementTests.cpp
    RestoreReportFormatTests.cpp
    ConfigDiscoveryTests.cpp
    ConfigBackupOutputTests.cpp
    ConfigConnectionTargetTests.cpp
    ConfigLayeredStoreTests.cpp
    ConfigProfileStoreTests.cpp
    ColumnTypeRoundTripTests.cpp
    CoreTests.cpp
    CompositeForeignKeyTests.cpp
    CompositeKeyGapTests.cpp
    CompositeKeyOrderingTests.cpp
    CxxModelPrinterTests.cpp
    CxxModelRegressionTests.cpp
    CxxModelRelationTests.cpp
    DataBinderTests.cpp
    NarrowTextCodePageTests.cpp
    DataSourceEnumeratorTests.cpp
    Ddl2CppColumnTypeTests.cpp
    PluginDiscoveryTests.cpp
    NoErrorDialogsTests.cpp
    PluginIngestionTests.cpp
    RuntimeRegressionTests.cpp
    PluginUnloadTests.cpp
    ProfileAddTests.cpp
    ProfileFileEditorTests.cpp
    ProfilePasswordTests.cpp
    ProfileCipherTests.cpp
    ProfilesLibraryTests.cpp
    ProfilesRegressionTests.cpp
    PreMigrateStepTests.cpp
    ProgressTaskTests.cpp
    UnicodeUpgradeProgressTests.cpp
    SecretResolverTests.cpp
    DataMapper/BatchTests.cpp
    DataMapper/CreateTests.cpp
    DataMapper/EagerLoadingTests.cpp
    DataMapper/MapperRegressionTests.cpp
    DataMapper/MiscTests.cpp
    DataMapper/PoolHealthTests.cpp
    DataMapper/NamingTests.cpp
    DataMapper/ReadTests.cpp
    DataMapper/RequiredFieldTests.cpp
    DataMapper/RowWiseFetchTests.cpp
    DataMapper/RelationShapeTests.cpp
    DataMapper/RelationTests.cpp
    DataMapper/NoexceptContractTests.cpp
    DataMapper/RelationLoadRoutingTests.cpp
    DataMapper/RelationResultTests.cpp
    DataMapper/BelongsToStateTests.cpp
    DataMapper/DescriptorRelationTests.cpp
    DataMapper/InstantiationCoverageTests.cpp
    DataMapper/StateTests.cpp
    DataMapper/ThroughMarkerTests.cpp
    DataMapper/TimestampTests.cpp
    FieldTests.cpp
    Int128Tests.cpp
    LargeTestDatabase/DataGenerator.cpp
    LargeTestDatabase/LargeTestDatabaseTests.cpp
    LegacySqlServerDriverTests.cpp
    MigrationRegressionTests.cpp
    MigrationPlanTextTests.cpp
    MigrationTests.cpp
    SchemaChangeStepsTests.cpp
    SchemaComparisonTests.cpp
    MigrationReflectionTests.cpp
    QueryBuilderRegressionTests.cpp
    QueryBuilderTests.cpp
    QueryFormatterTests.cpp
    SqlErrorDetectionTests.cpp
    SqlErrorSeamTests.cpp
    SqlFaultSeamTests.cpp
    SqlGuidTests.cpp
    SqlLoggerTests.cpp
    SqlPreparedStatementCacheTests.cpp
    SqlQueryTimeoutTests.cpp
    SqlStatisticsTests.cpp
    MigrationLockTests.cpp
    SqlConnectionBorrowTests.cpp
    SqlConnectionDbTests.cpp
    SqlBinaryAndTextDbTests.cpp
    SqlConnectInfoEdgeTests.cpp
    SqlDateTimeArithmeticTests.cpp
    SqlDateTimeDbTests.cpp
    DriverDispatchTests.cpp
    DriverSeamTests.cpp
    FastPathHookTests.cpp
    FastPathTests.cpp
    SqlDynamicNumericTests.cpp
    SqlNumericTests.cpp
    SqlRealNameTests.cpp
    SqlRetryPolicyTests.cpp
    SqlSchemaDbTests.cpp
    SqlStatementBatchFetchTests.cpp
    SqlStatementPrefetchTests.cpp
    SqlStatementDbTests.cpp
    StatementRegressionTests.cpp
    SqlStatementParameterLifetimeTests.cpp
    SqlTransactionTests.cpp
    ThreadSafeQueueTests.cpp
    SqlVariantAccessorTests.cpp
    SqlVariantDbTests.cpp
    SqlBackup/ArchivePathTests.cpp
    SqlBackup/BackupFidelityTests.cpp
    SqlBackup/BackupRegressionTests.cpp
    SqlBackup/ArchiveVerificationTests.cpp
    SqlBackup/AttachmentsTests.cpp
    SqlBackup/AllColumnTypesTests.cpp
    SqlBackup/EncodingRoundTripTests.cpp
    SqlBackup/LegacyLobTests.cpp
    SqlBackup/RawColumnSliceTests.cpp
    SqlBackup/RestoreCharPaddingTests.cpp
    SqlBackup/RestoreConversionTests.cpp
    SqlBackup/RestoreGuidTextTests.cpp
    SqlBackup/BatchManagerIntegrationTests.cpp
    SqlBackup/ChunkPlannerTests.cpp
    SqlBackup/CommonHelpersTests.cpp
    SqlBackup/ConnectionPoolTests.cpp
    SqlBackup/ProgressManagerTests.cpp
    SqlBackup/RestoreFailureIsolationTests.cpp
    SqlBackup/RestoreFailureLogTests.cpp
    SqlBackup/RestoreFaultTests.cpp
    SqlBackup/RowIsolationTests.cpp
    SqlBackup/BatchManagerTests.cpp
    SqlBackup/MsgPackChunkFormatsTests.cpp
    SqlBackup/BatchManagerIntegrationTests.cpp
    SqlBackup/BatchManagerTests.cpp
    SqlBackup/MsgPackChunkFormatsTests.cpp
    SqlBackup/MultiPkTests.cpp
    SqlBackup/MultiSchemaTests.cpp
    SqlBackup/Benchmarks.cpp
    SqlBackup/MetadataRedactionTests.cpp
    SqlBackup/ParseSchemaTests.cpp
    SqlBackup/RobustnessTests.cpp
    SqlBackup/Sha256Tests.cpp
    SqlBackup/TableFilterTests.cpp
    SqlBackup/WorkerChunkArchiveTests.cpp
    SqlBackup/Tests.cpp
    SqlBackup/SqlBackupCompositeFKTests.cpp
    SqlBackup/SqlBackupIndexTests.cpp
    SqlBackup/ProductionReadinessTests.cpp
    SqlBackup/BoolColumnTests.cpp
    SqlBackup/IdentifierQuotingTests.cpp
    SqlBackup/ArchiveLimitsTests.cpp
    SplitFileWriterTests.cpp
    dbtool/StandardProgressManagerTests.cpp
    dbtool/BackupDiffTests.cpp
    dbtool/BackupRequirementReportTests.cpp
    dbtool/CommandAccessTests.cpp
    dbtool/MigrationSourceTests.cpp
    dbtool/NewMigrationTests.cpp
    dbtool/SchemaDiffReportTests.cpp
    dbtool/TaskProgressRendererTests.cpp
    dbtool/TextColumnsTests.cpp
    dbtool/UnicodeUpgradeReportTests.cpp
    UnicodeConverterTests.cpp
    Utils.cpp
    UtilsTests.cpp
    Zip/ZipTests.cpp
)

# The test TUs that need ODBC, grouped by the reason. Without ODBC they are taken out of SOURCE_FILES; an ODBC build
# compiles SOURCE_FILES unchanged, in its order.
set(ODBC_ONLY_TEST_SOURCES
    # The SqlBackup engine: built with ODBC only (Decision 5).
    SqlBackup/ArchivePathTests.cpp
    SqlBackup/BackupFidelityTests.cpp
    SqlBackup/BackupRegressionTests.cpp
    SqlBackup/ArchiveVerificationTests.cpp
    SqlBackup/AllColumnTypesTests.cpp
    SqlBackup/EncodingRoundTripTests.cpp
    SqlBackup/LegacyLobTests.cpp
    SqlBackup/RawColumnSliceTests.cpp
    SqlBackup/RestoreCharPaddingTests.cpp
    SqlBackup/RestoreConversionTests.cpp
    SqlBackup/RestoreGuidTextTests.cpp
    SqlBackup/BatchManagerIntegrationTests.cpp
    SqlBackup/ChunkPlannerTests.cpp
    SqlBackup/CommonHelpersTests.cpp
    SqlBackup/ConnectionPoolTests.cpp
    SqlBackup/ProgressManagerTests.cpp
    SqlBackup/RestoreFailureIsolationTests.cpp
    SqlBackup/RestoreFailureLogTests.cpp
    SqlBackup/RestoreFaultTests.cpp
    SqlBackup/RowIsolationTests.cpp
    SqlBackup/BatchManagerTests.cpp
    SqlBackup/MsgPackChunkFormatsTests.cpp
    SqlBackup/MultiPkTests.cpp
    SqlBackup/Benchmarks.cpp
    SqlBackup/MetadataRedactionTests.cpp
    SqlBackup/ParseSchemaTests.cpp
    SqlBackup/RobustnessTests.cpp
    SqlBackup/TableFilterTests.cpp
    SqlBackup/WorkerChunkArchiveTests.cpp
    SqlBackup/Tests.cpp
    SqlBackup/SqlBackupCompositeFKTests.cpp
    SqlBackup/SqlBackupIndexTests.cpp
    SqlBackup/ProductionReadinessTests.cpp
    SqlBackup/BoolColumnTests.cpp
    SqlBackup/IdentifierQuotingTests.cpp
    # Zip: built with ODBC only (Decision 5).
    Zip/ZipTests.cpp
    # The ODBC driver itself: its API, handles, diagnostics, data sources, fault seams and block cursor.
    NarrowTextCodePageTests.cpp
    LegacySqlServerDriverTests.cpp
    SqlFaultSeamTests.cpp
    SqlErrorSeamTests.cpp
    SqlConnectionBorrowTests.cpp
    SqlStatementBatchFetchTests.cpp
)
if(NOT LIGHTWEIGHT_HAS_ODBC)
    list(REMOVE_ITEM SOURCE_FILES ${ODBC_ONLY_TEST_SOURCES})
endif()

# The test TUs that use the tools or the profiles library (dbtool_lib, tools_shared, Lightweight::Profiles).
set(TOOLS_ONLY_TEST_SOURCES
    ConfigDiscoveryTests.cpp
    ConfigBackupOutputTests.cpp
    ConfigConnectionTargetTests.cpp
    ConfigLayeredStoreTests.cpp
    ConfigProfileStoreTests.cpp
    PluginDiscoveryTests.cpp
    PluginIngestionTests.cpp
    RuntimeRegressionTests.cpp
    PluginUnloadTests.cpp
    ProfileAddTests.cpp
    ProfileFileEditorTests.cpp
    ProfilePasswordTests.cpp
    ProfileCipherTests.cpp
    ProfilesLibraryTests.cpp
    ProfilesRegressionTests.cpp
    SecretResolverTests.cpp
    SplitFileWriterTests.cpp
    dbtool/StandardProgressManagerTests.cpp
    dbtool/BackupDiffTests.cpp
    dbtool/BackupRequirementReportTests.cpp
    dbtool/CommandAccessTests.cpp
    dbtool/MigrationSourceTests.cpp
    dbtool/NewMigrationTests.cpp
    dbtool/SchemaDiffReportTests.cpp
    dbtool/TaskProgressRendererTests.cpp
    dbtool/TextColumnsTests.cpp
    dbtool/UnicodeUpgradeReportTests.cpp
    BackupRecordingTests.cpp
    RestoreReportFormatTests.cpp
    DataSourceEnumeratorTests.cpp
    SqlBackup/ArchiveLimitsTests.cpp
    SqlBackup/AttachmentsTests.cpp
    SqlBackup/MultiSchemaTests.cpp
)
if(NOT LIGHTWEIGHT_TEST_TOOLS)
    list(REMOVE_ITEM SOURCE_FILES ${TOOLS_ONLY_TEST_SOURCES})
endif()

list(APPEND SOURCE_FILES
    DataMapper/AsynchronousTests.cpp
    Async/TaskTests.cpp
    Async/ExecutorTests.cpp
    Async/OffloadTests.cpp
    Async/AsyncDbTests.cpp
    Async/AsyncPoolTests.cpp
    Async/AsyncTransactionTests.cpp
    Async/StdexecBackingTests.cpp
    Async/SenderTests.cpp
)

# The native SQLite3 driver's own tests, only when that driver is built.
if("SQLITE3" IN_LIST LIGHTWEIGHT_DRIVERS)
    list(APPEND SOURCE_FILES Sqlite3DriverTests.cpp Sqlite3SchemaTests.cpp)
    # The on-disk proof that both drivers store and read the same: needs the two of them.
    if(LIGHTWEIGHT_HAS_ODBC)
        list(APPEND SOURCE_FILES CrossDriverTests.cpp CrossDriverSchemaTests.cpp ClassifierParityTests.cpp CoexistenceTests.cpp)
    endif()
    # One of them calls SQLite directly on the library's own connection, so it is compiled only where the test
    # provably shares the library's SQLite instance: a shared SQLite package (LIGHTWEIGHT_SQLITE3_SHARED, see
    # cmake/LightweightSqlite3.cmake). vcpkg's default Linux/macOS triplets are static, and the CPM fallback is a
    # static library linked PRIVATE into Lightweight: linking either into the test as well would put a second SQLite
    # into the process.
    if(LIGHTWEIGHT_SQLITE3_SHARED)
        target_link_libraries(LightweightTest PRIVATE ${LIGHTWEIGHT_SQLITE3_TARGET})
        target_compile_definitions(LightweightTest PRIVATE LIGHTWEIGHT_TEST_SHARES_SQLITE)
    endif()
endif()

# DocExampleTests.cpp mirrors docs/sql-to-lightweight.md verbatim (enforced by
# scripts/check-doc-snippets.py), so its snippet regions must use the stable C++20 member-pointer
# API (e.g. &Employee::salary) that users actually write — not the reflection-only Member(...) test
# macro. That API is not expressible under the experimental C++26 reflection mode, so exclude this
# translation unit there. It is still compiled and executed against every DBMS in all other builds.
if(NOT LIGHTWEIGHT_CXX26_REFLECTION)
    list(APPEND SOURCE_FILES DocExampleTests.cpp)
    # Guards the reflection-cpp-free paths for described records (#728). Its records inherit a column,
    # which C++26 reflection's nonstatic_data_members_of() does not list, so it applies to reflection-cpp only.
    list(APPEND SOURCE_FILES DataMapper/DescriptorOnlyRecordTests.cpp)
endif()

target_sources(LightweightTest PRIVATE ${SOURCE_FILES})

enable_testing()

# Optional extra arguments to pass to test executables
# Usage: cmake -DLIGHTWEIGHT_TEST_ARGS="--test-env=sqlite3" ...
# Or:    ctest --preset clang-debug (after configuring with the above)
set(LIGHTWEIGHT_TEST_ARGS "" CACHE STRING "Extra arguments to pass to test executables")
separate_arguments(LIGHTWEIGHT_TEST_ARGS_LIST NATIVE_COMMAND "${LIGHTWEIGHT_TEST_ARGS}")

add_test(NAME LightweightTest COMMAND LightweightTest ${LIGHTWEIGHT_TEST_ARGS_LIST})

if(NOT LIGHTWEIGHT_HAS_ODBC)
    # A build without ODBC refuses an ODBC test environment (and ODBC_CONNECTION_STRING): the fixture says so and
    # exits non-zero before any test case runs.
    add_test(NAME LightweightTestRejectsOdbcEnv COMMAND LightweightTest --test-env=sqlite3)
    set_tests_properties(LightweightTestRejectsOdbcEnv PROPERTIES
        PASS_REGULAR_EXPRESSION "needs a build with ODBC"
        FAIL_REGULAR_EXPRESSION "Running test cases against"
    )
    # The same for an ODBC connection string in the environment, with no test environment named. ENVIRONMENT is a
    # list, so the string's own ';' is escaped: unescaped, the variable would end at it.
    add_test(NAME LightweightTestRejectsOdbcConnectionString COMMAND LightweightTest)
    set_tests_properties(LightweightTestRejectsOdbcConnectionString PROPERTIES
        ENVIRONMENT "ODBC_CONNECTION_STRING=DRIVER={SQLite3}\;Database=refused.db"
        PASS_REGULAR_EXPRESSION "needs a build with ODBC"
        FAIL_REGULAR_EXPRESSION "Running test cases against"
    )
endif()

install(TARGETS LightweightTest DESTINATION bin)

# The dbtool tests and PluginUnloadTests.cpp, with the migration plugin fixtures they load: only with the
# tools.
if(LIGHTWEIGHT_TEST_TOOLS)
    install(FILES test_dbtool.py DESTINATION ${CMAKE_INSTALL_DATADIR}/Lightweight/tests)

    add_subdirectory(dummy_migration_plugin)
    add_subdirectory(dummy_migration_plugin_2)
    add_subdirectory(post_migrate_plugin)
    # PluginUnloadTests.cpp loads the post-migrate fixture plugin in-process and finds it relative to the
    # test executable. Only the file name is passed: an absolute path here would differ per checkout in the
    # compile command of every test object, and a shared compile cache could then never reuse them.
    target_compile_definitions(LightweightTest PRIVATE LIGHTWEIGHT_TEST_POST_MIGRATE_PLUGIN="$<TARGET_FILE_NAME:post_migrate_plugin>")
    add_dependencies(LightweightTest post_migrate_plugin)
    add_subdirectory(compat_policy_plugin)
    add_subdirectory(seed_row_fixture)
    add_subdirectory(gui_workflow_fixtures)
endif()

# Register dbtool integration test. Python runs only the dbtool integration suite, which exists only with the tools.
if(LIGHTWEIGHT_TEST_TOOLS)
    find_package(Python3 REQUIRED COMPONENTS Interpreter)
else()
    find_package(Python3 COMPONENTS Interpreter)
endif()

# Enable coverage instrumentation and add coverage targets. This must come
# after find_package(Python3): the per-environment coverage targets run the
# dbtool integration suite (test_dbtool.py) via Python3_EXECUTABLE.
if(ENABLE_COVERAGE)
    enable_coverage_for_target(LightweightTest)
    add_coverage_targets(LightweightTest)
endif()
if(WIN32)
    set(SQLITE_DRIVER_NAME "{SQLite3 ODBC Driver}")
else()
    set(SQLITE_DRIVER_NAME "SQLite3")
endif()
add_subdirectory(migration_exit)
add_subdirectory(unset_default)

# The package consumer tests forward the toolchain settings of this build, so the consumer is configured exactly like
# the library was. The consumer links the (possibly instrumented) installed library, so it must be built with the
# parent's sanitizer / coverage flags too, or the link or the run would fail.
string(REPLACE ";" "|" _lw_pkg_prefix_path "${CMAKE_PREFIX_PATH}")
set(_lw_pkg_compile_flags ${SANITIZER_COMPILE_OPTIONS})
set(_lw_pkg_link_flags ${SANITIZER_LINK_OPTIONS})
if(ENABLE_COVERAGE)
    list(APPEND _lw_pkg_link_flags --coverage)
endif()
list(JOIN _lw_pkg_compile_flags " " _lw_pkg_compile_flags)
list(JOIN _lw_pkg_link_flags " " _lw_pkg_link_flags)
set(_lw_pkg_test_args
    -DBUILD_DIR=${CMAKE_BINARY_DIR}
    -DSOURCE_DIR=${PROJECT_SOURCE_DIR}
    "-DGENERATOR=${CMAKE_GENERATOR}"
    "-DMAKE_PROGRAM=${CMAKE_MAKE_PROGRAM}"
    "-DTOOLCHAIN_FILE=${CMAKE_TOOLCHAIN_FILE}"
    "-DTARGET_TRIPLET=${VCPKG_TARGET_TRIPLET}"
    "-DPREFIX_PATH=${_lw_pkg_prefix_path}"
    "-DBUILD_TYPE=$<CONFIG>"
    "-DLIBDIR=${CMAKE_INSTALL_LIBDIR}"
    "-DCXX_COMPILER=${CMAKE_CXX_COMPILER}"
    "-DCOMPILE_FLAGS=${_lw_pkg_compile_flags}"
    "-DLINK_FLAGS=${_lw_pkg_link_flags}"
)

# The installed package of a build with the SQLite3 driver must serve a standalone consumer: every installed header
# compiles on its own, and a program opening a SQLite database natively builds and runs against the install tree
# (cmake/tests/SqlitePackageConsumerTest.cmake). With modules, a second consumer imports the Lightweight module. The
# package tests share one RESOURCE_LOCK: each installs this build tree, and those installs write the same
# install_manifest_<component>.txt files in it.
if("SQLITE3" IN_LIST LIGHTWEIGHT_DRIVERS)
    add_test(NAME SqlitePackageConsumerTest
        COMMAND ${CMAKE_COMMAND} ${_lw_pkg_test_args}
            -DSHARED=${LIGHTWEIGHT_BUILD_SHARED} -DPACKAGE_MODULES=${LIGHTWEIGHT_BUILD_MODULES}
            -P ${PROJECT_SOURCE_DIR}/cmake/tests/SqlitePackageConsumerTest.cmake
    )
    set_tests_properties(SqlitePackageConsumerTest PROPERTIES RESOURCE_LOCK LightweightPackageInstall)
    # The module consumer (`import Lightweight;`) only where importing the module is known to work: Clang 22 or newer
    # with its GNU-style driver and a clang-scan-deps CMake found to scan for imports (the modules build itself already
    # needs CMake 3.28). Every compiler keeps building the module; only importing it is not tested elsewhere.
    if(LIGHTWEIGHT_BUILD_MODULES)
        set(_lw_module_consumer_skipped)
        if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
            set(_lw_module_consumer_skipped
                "importing the module crashes GCC 14 (internal compiler error; this is ${CMAKE_CXX_COMPILER_VERSION})")
        elseif(NOT CMAKE_CXX_COMPILER_ID STREQUAL "Clang" OR NOT CMAKE_CXX_COMPILER_FRONTEND_VARIANT STREQUAL "GNU")
            set(_lw_module_consumer_skipped
                "importing the module is checked with Clang (GNU-style driver) only, not ${CMAKE_CXX_COMPILER_ID}")
        elseif(CMAKE_CXX_COMPILER_VERSION VERSION_LESS 22)
            set(_lw_module_consumer_skipped
                "importing the module is checked with Clang 22 or newer, not ${CMAKE_CXX_COMPILER_VERSION}")
        elseif(NOT CMAKE_CXX_COMPILER_CLANG_SCAN_DEPS)
            set(_lw_module_consumer_skipped "CMake found no clang-scan-deps to scan for imports")
        endif()
        if(_lw_module_consumer_skipped)
            message(STATUS "Lightweight: SqliteModuleConsumerTest not registered: ${_lw_module_consumer_skipped}")
        else()
            add_test(NAME SqliteModuleConsumerTest
                COMMAND ${CMAKE_COMMAND} ${_lw_pkg_test_args}
                    -DSHARED=${LIGHTWEIGHT_BUILD_SHARED} -DPACKAGE_MODULES=${LIGHTWEIGHT_BUILD_MODULES} -DMODULES=ON
                    -P ${PROJECT_SOURCE_DIR}/cmake/tests/SqlitePackageConsumerTest.cmake
            )
            set_tests_properties(SqliteModuleConsumerTest PROPERTIES RESOURCE_LOCK LightweightPackageInstall)
        endif()
        unset(_lw_module_consumer_skipped)
    endif()
endif()

# The dbtool integration suite, the key-ring configuration and the profiles package: the tools are built with ODBC
# only (Decision 4), and can be switched off.
if(NOT LIGHTWEIGHT_TEST_TOOLS)
    return()
endif()

add_test(NAME DbToolIntegrationTest
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test_dbtool.py
        --dbtool $<TARGET_FILE:dbtool>
        --plugins-dir $<TARGET_FILE_DIR:dummy_migration_plugin>
        --connection-string "DRIVER=${SQLITE_DRIVER_NAME};Database=test_dbtool_ctest.db"
        ${LIGHTWEIGHT_TEST_ARGS_LIST}
)

# An output directory that cannot be created, here one below a file, is an error message and no crash.
add_test(NAME Ddl2CppUncreatableOutputDirectoryTest
    COMMAND ddl2cpp --connection-string "DRIVER=${SQLITE_DRIVER_NAME};Database=:memory:"
        --output "${CMAKE_CURRENT_SOURCE_DIR}/CMakeLists.txt/generated"
)
set_tests_properties(Ddl2CppUncreatableOutputDirectoryTest PROPERTIES
    PASS_REGULAR_EXPRESSION "Cannot create the output directory")

# Script-mode tests for the dbtool master key ring resolution (cmake/DbtoolKeyRing.cmake).
add_test(NAME DbtoolKeyRingConfigTest
    COMMAND ${CMAKE_COMMAND} -P ${PROJECT_SOURCE_DIR}/cmake/tests/DbtoolKeyRingTest.cmake
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
)

# The installed package must provide Lightweight::Profiles to a standalone consumer.
add_test(NAME ProfilesPackageTest
    COMMAND ${CMAKE_COMMAND} ${_lw_pkg_test_args}
        -P ${PROJECT_SOURCE_DIR}/cmake/tests/ProfilesPackageTest.cmake
)
set_tests_properties(ProfilesPackageTest PROPERTIES RESOURCE_LOCK LightweightPackageInstall)

# The Lightweight::Profiles shared library must export nothing but its own namespace (POSIX only:
# Windows exports nothing without __declspec).
if(UNIX)
    add_test(NAME ProfilesExportsTest
        COMMAND ${CMAKE_COMMAND} -DLIB=$<TARGET_FILE:LightweightProfiles> -P ${PROJECT_SOURCE_DIR}/cmake/tests/ProfilesExportsTest.cmake
    )
endif()
