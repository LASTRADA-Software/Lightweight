# The compile-time benchmark includes entities/Table99.hpp, one of the entity headers `ddl2cpp` generates into entities/
# (how_to.md, sections 1-3). Without it benchmark.cpp cannot compile, so the target exists only once it is generated.
if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/entities/Table99.hpp)
    add_executable(LightweightBenchmark benchmark.cpp)
    target_compile_features(LightweightBenchmark PUBLIC cxx_std_23)
    target_link_libraries(LightweightBenchmark Lightweight::Lightweight)

    # When the entities were generated with `ddl2cpp --generate-instantiations`, the headers carry
    # `extern template` declarations, so the heavy relation machinery must be linked from the generated
    # instantiation library instead of being instantiated in benchmark.cpp.
    if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/entities/CMakeLists.txt)
        add_subdirectory(entities)
        target_link_libraries(LightweightBenchmark LightweightEntities)
    endif()
else()
    message(STATUS "LightweightBenchmark skipped: src/benchmark/entities/Table99.hpp is not generated (src/benchmark/how_to.md, sections 1-3)")
endif()

# Runtime benchmark for relation loading (issue #563): measures wall-clock time and statement counts
# of the on-demand loaders against `With<>()` eager loading. Needs a live database to run, but builds
# without one.
add_executable(LightweightRelationBenchmark relations_runtime.cpp)
target_compile_features(LightweightRelationBenchmark PUBLIC cxx_std_23)
target_link_libraries(LightweightRelationBenchmark Lightweight::Lightweight)

# Runtime benchmark for the prepared-statement cache (issue #552): measures repeated-prepare
# workloads with the connection cache off and on, so the feature can be judged on numbers. Needs a
# live database to run, but builds without one.
add_executable(LightweightPreparedStatementCacheBenchmark prepared_statement_cache.cpp)
target_compile_features(LightweightPreparedStatementCacheBenchmark PUBLIC cxx_std_23)
target_link_libraries(LightweightPreparedStatementCacheBenchmark Lightweight::Lightweight)

# Runtime benchmark for the bind/fetch hot paths (single-row statements, batches, DataMapper). Records
# per-run timings as JSON for scripts/bench-compare.py. Needs a live database to run, but builds without one.
add_executable(LightweightBindFetchBenchmark bind_fetch.cpp)
target_compile_features(LightweightBindFetchBenchmark PUBLIC cxx_std_23)
target_link_libraries(LightweightBindFetchBenchmark Lightweight::Lightweight)

# Statement-level comparison of the native SQLite3 driver with ODBC + SQLite3: the workloads of
# bind_fetch_cases.hpp on both drivers, fresh databases, both minima and their ratio. Needs both drivers.
if("ODBC" IN_LIST LIGHTWEIGHT_DRIVERS AND "SQLITE3" IN_LIST LIGHTWEIGHT_DRIVERS)
    add_executable(LightweightSqliteDriverBenchmark sqlite_drivers.cpp)
    target_compile_features(LightweightSqliteDriverBenchmark PUBLIC cxx_std_23)
    target_link_libraries(LightweightSqliteDriverBenchmark Lightweight::Lightweight)
endif()

# Compilation-time profiling. When enabled (and building with Clang), emit a
# Chrome-trace (`benchmark.cpp.json`) next to the object file that
# measure_compile_time.py aggregates into per-template-instantiation timings.
option(LIGHTWEIGHT_BENCHMARK_TIME_TRACE "Emit -ftime-trace for the benchmark target" OFF)
if(LIGHTWEIGHT_BENCHMARK_TIME_TRACE AND TARGET LightweightBenchmark)
    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        target_compile_options(LightweightBenchmark PRIVATE -ftime-trace -ftime-trace-granularity=100)
    else()
        message(WARNING "LIGHTWEIGHT_BENCHMARK_TIME_TRACE requires Clang; ignoring for ${CMAKE_CXX_COMPILER_ID}")
    endif()
endif()
