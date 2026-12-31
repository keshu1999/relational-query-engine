add_library(rqe_test_support STATIC common/generated_scan.cpp)
target_include_directories(rqe_test_support PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(rqe_test_support
    PUBLIC rqe
    PRIVATE rqe_project_options rqe_project_warnings
)

add_executable(rqe_value_test unit/value_test.cpp)

target_link_libraries(rqe_value_test
    PRIVATE
        rqe_test_support
        rqe
        rqe_project_options
        rqe_project_warnings
)

add_test(NAME value COMMAND rqe_value_test)

add_executable(rqe_column_test unit/column_test.cpp)

target_link_libraries(rqe_column_test
    PRIVATE
        rqe_test_support
        rqe
        rqe_project_options
        rqe_project_warnings
)

add_test(NAME column COMMAND rqe_column_test)

add_executable(rqe_schema_test unit/schema_test.cpp)

target_link_libraries(rqe_schema_test
    PRIVATE
        rqe_test_support
        rqe
        rqe_project_options
        rqe_project_warnings
)

add_test(NAME schema COMMAND rqe_schema_test)

add_executable(rqe_row_test unit/row_test.cpp)

target_link_libraries(rqe_row_test
    PRIVATE
        rqe_test_support
        rqe
        rqe_project_options
        rqe_project_warnings
)

add_test(NAME row COMMAND rqe_row_test)

add_executable(rqe_row_comparator_test unit/row_comparator_test.cpp)

target_link_libraries(rqe_row_comparator_test
    PRIVATE
        rqe_test_support
        rqe
        rqe_project_options
        rqe_project_warnings
)

add_test(NAME row_comparator COMMAND rqe_row_comparator_test)

add_executable(rqe_merge_sort_test unit/merge_sort_test.cpp)

target_link_libraries(rqe_merge_sort_test
    PRIVATE
        rqe_test_support
        rqe
        rqe_project_options
        rqe_project_warnings
)

add_test(NAME merge_sort COMMAND rqe_merge_sort_test)

add_executable(rqe_scan_test unit/scan_test.cpp)

target_link_libraries(rqe_scan_test
    PRIVATE
        rqe_test_support
        rqe
        rqe_project_options
        rqe_project_warnings
)

add_test(NAME scan COMMAND rqe_scan_test)

add_executable(rqe_sort_metrics_test unit/sort_metrics_test.cpp)
target_link_libraries(rqe_sort_metrics_test PRIVATE rqe_test_support rqe rqe_project_options rqe_project_warnings)
add_test(NAME sort_metrics COMMAND rqe_sort_metrics_test)

add_executable(rqe_loser_tree_test unit/loser_tree_test.cpp)
target_link_libraries(rqe_loser_tree_test PRIVATE rqe_test_support rqe rqe_project_options rqe_project_warnings)
add_test(NAME loser_tree COMMAND rqe_loser_tree_test)

add_executable(rqe_sort_test unit/sort_test.cpp)
target_link_libraries(rqe_sort_test PRIVATE rqe_test_support rqe rqe_project_options rqe_project_warnings)
add_test(NAME sort_operator COMMAND rqe_sort_test)

add_executable(rqe_tier_sort_test integration/tier_sort_test.cpp)
target_link_libraries(rqe_tier_sort_test PRIVATE rqe_test_support rqe_query_plans rqe_project_options rqe_project_warnings ${CMAKE_DL_LIBS})
add_test(NAME tier_sort COMMAND rqe_tier_sort_test)
set_tests_properties(tier_sort PROPERTIES LABELS "integration;sort;storage")

add_executable(rqe_filter_test unit/filter_test.cpp)
target_link_libraries(rqe_filter_test PRIVATE rqe_test_support rqe rqe_project_options rqe_project_warnings)
add_test(NAME filter_operator COMMAND rqe_filter_test)

add_executable(rqe_sql_parser_test unit/sql_parser_test.cpp)
target_link_libraries(rqe_sql_parser_test PRIVATE rqe_test_support rqe_sql rqe_project_options rqe_project_warnings)
add_test(NAME sql_parser COMMAND rqe_sql_parser_test)

add_executable(rqe_sql_line_editor_test unit/sql_line_editor_test.cpp)
target_link_libraries(rqe_sql_line_editor_test PRIVATE rqe_test_support rqe_sql rqe_project_options rqe_project_warnings)
add_test(NAME sql_line_editor COMMAND rqe_sql_line_editor_test)

# The SQL shell's tests, as queries and their meaning, write safety, and the shell's own input and output.
foreach(part IN ITEMS query write io)
    add_executable(rqe_sql_shell_${part}_test unit/sql_shell_${part}_test.cpp)
    target_link_libraries(rqe_sql_shell_${part}_test PRIVATE rqe_test_support rqe_sql rqe_project_options rqe_project_warnings)
    add_test(NAME sql_shell_${part} COMMAND rqe_sql_shell_${part}_test)
endforeach()

# Replaces the global allocator to fail one chosen allocation, which needs aligned_alloc, so it runs where that exists.
if(NOT WIN32)
    add_executable(rqe_sql_allocation_failure_test unit/sql_allocation_failure_test.cpp)
    target_link_libraries(rqe_sql_allocation_failure_test PRIVATE rqe_test_support rqe_sql rqe_project_options rqe_project_warnings)
    # The replacement operator delete frees what the replacement operator new took from malloc, which GCC cannot see once inlined.
    target_compile_options(rqe_sql_allocation_failure_test PRIVATE $<$<CXX_COMPILER_ID:GNU>:-Wno-mismatched-new-delete>)
    add_test(NAME sql_allocation_failure COMMAND rqe_sql_allocation_failure_test)
    set_tests_properties(sql_allocation_failure PROPERTIES LABELS "unit;sql")
endif()

# Signals, and the driver processes that receive them, need POSIX.
if(NOT WIN32)
    add_executable(rqe_interrupt_test unit/interrupt_test.cpp)
    target_link_libraries(rqe_interrupt_test PRIVATE rqe_test_support rqe rqe_project_options rqe_project_warnings)
    add_test(NAME interrupt COMMAND rqe_interrupt_test)
    set_tests_properties(interrupt PROPERTIES LABELS "unit")

    add_executable(rqe_interruptible_io_test unit/interruptible_io_test.cpp)
    target_link_libraries(rqe_interruptible_io_test PRIVATE rqe_test_support rqe rqe_project_options rqe_project_warnings)
    add_test(NAME interruptible_io COMMAND rqe_interruptible_io_test)
    set_tests_properties(interruptible_io PROPERTIES LABELS "unit;storage")

    add_executable(rqe_driver_interrupt_test integration/driver_interrupt_test.cpp)
    target_link_libraries(rqe_driver_interrupt_test PRIVATE rqe_test_support rqe_project_options rqe_project_warnings)
    add_test(NAME driver_interrupts COMMAND rqe_driver_interrupt_test $<TARGET_FILE:rqe_driver>)
    set_tests_properties(driver_interrupts PROPERTIES LABELS "driver;sql;sort")
endif()

add_executable(rqe_limit_test unit/limit_test.cpp)
target_link_libraries(rqe_limit_test PRIVATE rqe_test_support rqe rqe_project_options rqe_project_warnings)
add_test(NAME limit_operator COMMAND rqe_limit_test)

add_executable(rqe_csv_test unit/csv_test.cpp)
target_link_libraries(rqe_csv_test PRIVATE rqe_test_support rqe rqe_project_options rqe_project_warnings)
add_test(NAME csv COMMAND rqe_csv_test)

add_executable(rqe_parse_test unit/parse_test.cpp)
target_link_libraries(rqe_parse_test PRIVATE rqe_test_support rqe rqe_project_options rqe_project_warnings)
add_test(NAME parse COMMAND rqe_parse_test)

add_executable(rqe_condition_test unit/condition_test.cpp)
target_link_libraries(rqe_condition_test PRIVATE rqe_test_support rqe rqe_project_options rqe_project_warnings)
add_test(NAME condition COMMAND rqe_condition_test)

add_executable(rqe_project_test unit/project_test.cpp)
target_link_libraries(rqe_project_test PRIVATE rqe_test_support rqe rqe_project_options rqe_project_warnings)
add_test(NAME project_operator COMMAND rqe_project_test)

add_executable(rqe_group_reducer_test unit/group_reducer_test.cpp)
target_link_libraries(rqe_group_reducer_test PRIVATE rqe_test_support rqe rqe_project_options rqe_project_warnings)
add_test(NAME group_reducer COMMAND rqe_group_reducer_test)

add_executable(rqe_in_stream_test unit/in_stream_test.cpp)
target_link_libraries(rqe_in_stream_test PRIVATE rqe_test_support rqe rqe_project_options rqe_project_warnings)
add_test(NAME in_stream_operator COMMAND rqe_in_stream_test)

add_executable(rqe_sort_grouping_test unit/sort_grouping_test.cpp)
target_link_libraries(rqe_sort_grouping_test PRIVATE rqe_test_support rqe rqe_project_options rqe_project_warnings)
add_test(NAME sort_grouping COMMAND rqe_sort_grouping_test)

add_executable(rqe_merge_join_test unit/merge_join_test.cpp)
target_link_libraries(rqe_merge_join_test PRIVATE rqe_test_support rqe rqe_project_options rqe_project_warnings)
add_test(NAME merge_join_operator COMMAND rqe_merge_join_test)

add_executable(rqe_hash_join_test unit/hash_join_test.cpp)
target_link_libraries(rqe_hash_join_test PRIVATE rqe_test_support rqe rqe_project_options rqe_project_warnings)
add_test(NAME hash_join_operator COMMAND rqe_hash_join_test)

add_executable(rqe_witness_join_test unit/witness_join_test.cpp)
target_link_libraries(rqe_witness_join_test PRIVATE rqe_test_support rqe rqe_project_options rqe_project_warnings)
add_test(NAME witness_join COMMAND rqe_witness_join_test)

add_executable(rqe_witness_hash_join_test unit/witness_hash_join_test.cpp)
target_link_libraries(rqe_witness_hash_join_test PRIVATE rqe_test_support rqe rqe_project_options rqe_project_warnings)
add_test(NAME witness_hash_join COMMAND rqe_witness_hash_join_test)

add_executable(rqe_witness_grouping_test unit/witness_grouping_test.cpp)
target_link_libraries(rqe_witness_grouping_test PRIVATE rqe_test_support rqe rqe_project_options rqe_project_warnings)
add_test(NAME witness_grouping COMMAND rqe_witness_grouping_test)

foreach(query IN ITEMS 1 2 3 4 5 6)
    add_executable(rqe_query_${query}_test plans/query_${query}_test.cpp)
    target_include_directories(rqe_query_${query}_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/plans)
    target_link_libraries(rqe_query_${query}_test
        PRIVATE rqe_test_support rqe_query_plans rqe_project_options rqe_project_warnings
    )
    add_test(NAME query_${query} COMMAND rqe_query_${query}_test)
    set_tests_properties(query_${query} PROPERTIES LABELS "queries")
endforeach()
set_tests_properties(query_1 query_2 query_3 query_4 PROPERTIES LABELS "queries;join")
set_tests_properties(query_5 query_6 PROPERTIES LABELS "queries;grouping")

add_executable(rqe_boundary_matrix_test integration/boundary_matrix_test.cpp)
target_link_libraries(rqe_boundary_matrix_test
    PRIVATE rqe_test_support rqe_query_plans rqe_project_options rqe_project_warnings
)
add_test(NAME boundary_matrix COMMAND rqe_boundary_matrix_test)
set_tests_properties(boundary_matrix PROPERTIES LABELS "boundary;sort;grouping;join;witness")

add_executable(rqe_witness_test unit/witness_test.cpp)
target_link_libraries(rqe_witness_test PRIVATE rqe_test_support rqe rqe_project_options rqe_project_warnings)
add_test(NAME witness_operator COMMAND rqe_witness_test)

add_executable(rqe_row_codec_test unit/row_codec_test.cpp)
target_link_libraries(rqe_row_codec_test PRIVATE rqe_test_support rqe rqe_project_options rqe_project_warnings)
add_test(NAME row_codec COMMAND rqe_row_codec_test)

add_executable(rqe_temp_run_file_test unit/temp_run_file_test.cpp)
target_link_libraries(rqe_temp_run_file_test PRIVATE rqe_test_support rqe rqe_project_options rqe_project_warnings)
add_test(NAME temp_run_file COMMAND rqe_temp_run_file_test)

add_executable(rqe_publish_file_test unit/publish_file_test.cpp)
target_link_libraries(rqe_publish_file_test PRIVATE rqe_test_support rqe rqe_project_options rqe_project_warnings)
add_test(NAME publish_file COMMAND rqe_publish_file_test)

add_executable(rqe_tier_run_test unit/tier_run_test.cpp)
target_link_libraries(rqe_tier_run_test PRIVATE rqe_test_support rqe rqe_project_options rqe_project_warnings)
add_test(NAME tier_run COMMAND rqe_tier_run_test)

add_executable(rqe_disk_quota_test unit/disk_quota_test.cpp)
target_link_libraries(rqe_disk_quota_test PRIVATE rqe_test_support rqe rqe_project_options rqe_project_warnings)
add_test(NAME disk_quota COMMAND rqe_disk_quota_test)

add_executable(rqe_run_file_test unit/run_file_test.cpp)
target_link_libraries(rqe_run_file_test PRIVATE rqe_test_support rqe rqe_project_options rqe_project_warnings)
add_test(NAME run_file COMMAND rqe_run_file_test)

add_executable(rqe_read_ahead_test unit/read_ahead_test.cpp)
target_link_libraries(rqe_read_ahead_test PRIVATE rqe_test_support rqe rqe_project_options rqe_project_warnings)
add_test(NAME read_ahead COMMAND rqe_read_ahead_test)

add_executable(rqe_file_scan_test unit/file_scan_test.cpp)
target_link_libraries(rqe_file_scan_test PRIVATE rqe_test_support rqe rqe_project_options rqe_project_warnings)
add_test(NAME file_scan COMMAND rqe_file_scan_test)

add_executable(rqe_result_writer_test unit/result_writer_test.cpp)
target_link_libraries(rqe_result_writer_test PRIVATE rqe_test_support rqe rqe_project_options rqe_project_warnings)
add_test(NAME result_writer COMMAND rqe_result_writer_test)

add_executable(rqe_generated_scan_test unit/generated_scan_test.cpp)

target_link_libraries(rqe_generated_scan_test
    PRIVATE
        rqe_test_support
        rqe
        rqe_project_options
        rqe_project_warnings
)

add_test(NAME generated_scan COMMAND rqe_generated_scan_test)

add_executable(rqe_execution_helpers_test unit/execution_helpers_test.cpp)

target_link_libraries(rqe_execution_helpers_test
    PRIVATE
        rqe_test_support
        rqe
        rqe_project_options
        rqe_project_warnings
)

add_test(NAME execution_helpers COMMAND rqe_execution_helpers_test)

add_executable(rqe_execution_context_test unit/execution_context_test.cpp)

target_link_libraries(rqe_execution_context_test
    PRIVATE
        rqe_test_support
        rqe
        rqe_project_options
        rqe_project_warnings
)

add_test(NAME execution_context COMMAND rqe_execution_context_test)

add_executable(rqe_project_execution_options_test unit/project_execution_options_test.cpp)
target_link_libraries(rqe_project_execution_options_test
    PRIVATE
        rqe_test_support
        rqe
        rqe_project_options
        rqe_project_warnings
)
add_test(NAME project_execution_options COMMAND rqe_project_execution_options_test)

# The options source alone, built against a MemHierarchy.h whose page sizes are still placeholders.
add_executable(rqe_project_options_placeholder_test unit/project_options_placeholder_test.cpp
    ${PROJECT_SOURCE_DIR}/src/project/execution_options.cpp)
target_include_directories(rqe_project_options_placeholder_test BEFORE PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/fixtures/memhierarchy_placeholders)
target_include_directories(rqe_project_options_placeholder_test PRIVATE ${PROJECT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(rqe_project_options_placeholder_test PRIVATE rqe_project_options rqe_project_warnings)
add_test(NAME project_options_placeholder COMMAND rqe_project_options_placeholder_test)

add_executable(rqe_memory_budget_test unit/memory_budget_test.cpp)
target_link_libraries(rqe_memory_budget_test
    PRIVATE
        rqe_test_support
        rqe
        rqe_project_options
        rqe_project_warnings
)
add_test(NAME memory_budget COMMAND rqe_memory_budget_test)

add_executable(rqe_budget_allocator_test unit/budget_allocator_test.cpp)
target_link_libraries(rqe_budget_allocator_test
    PRIVATE
        rqe_test_support
        rqe
        rqe_project_options
        rqe_project_warnings
)
add_test(NAME budget_allocator COMMAND rqe_budget_allocator_test)

# An existing regular file cannot serve as a temporary directory.
# The platform temp settings are overridden only in this child process, so no filesystem changes occur.
add_test(NAME execution_context_explicit_options
    COMMAND ${CMAKE_COMMAND} -E env
        "TMPDIR=${CMAKE_CURRENT_SOURCE_DIR}/CMakeLists.txt"
        "TMP=${CMAKE_CURRENT_SOURCE_DIR}/CMakeLists.txt"
        "TEMP=${CMAKE_CURRENT_SOURCE_DIR}/CMakeLists.txt"
        "TEMPDIR=${CMAKE_CURRENT_SOURCE_DIR}/CMakeLists.txt"
        $<TARGET_FILE:rqe_execution_context_test> --explicit-options-only
)

set_tests_properties(
    value column schema row row_comparator merge_sort loser_tree sort_metrics scan sort_operator filter_operator witness_operator generated_scan
    condition parse project_operator
    execution_helpers execution_context execution_context_explicit_options
    project_execution_options project_options_placeholder memory_budget budget_allocator
    row_codec temp_run_file publish_file disk_quota tier_run run_file file_scan result_writer
    group_reducer in_stream_operator sort_grouping witness_grouping merge_join_operator hash_join_operator witness_join witness_hash_join
    PROPERTIES LABELS "unit"
)
set_tests_properties(row_comparator merge_sort loser_tree sort_metrics sort_operator PROPERTIES LABELS "unit;sort")
set_tests_properties(group_reducer in_stream_operator PROPERTIES LABELS "unit;grouping")
set_tests_properties(witness_operator project_operator PROPERTIES LABELS "unit;witness")
set_tests_properties(witness_grouping PROPERTIES LABELS "unit;grouping;witness")
set_tests_properties(sort_grouping PROPERTIES LABELS "unit;sort;grouping")
set_tests_properties(merge_join_operator hash_join_operator PROPERTIES LABELS "unit;join")
set_tests_properties(witness_join witness_hash_join PROPERTIES LABELS "unit;join;witness")
set_tests_properties(row_codec temp_run_file publish_file disk_quota tier_run run_file file_scan result_writer csv PROPERTIES LABELS "unit;storage")
set_tests_properties(read_ahead PROPERTIES LABELS "unit;storage;sort")
set_tests_properties(sql_parser sql_shell_query sql_shell_write sql_shell_io sql_line_editor PROPERTIES LABELS "unit;sql")
set_tests_properties(limit_operator PROPERTIES LABELS "unit")

foreach(driver_case IN ITEMS default scan sort witness help unknown extra witness_extra)
    add_test(NAME driver_${driver_case}
        COMMAND ${CMAKE_COMMAND}
            "-DDRIVER=$<TARGET_FILE:rqe_driver>"
            "-DCASE=${driver_case}"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/driver_cli_test.cmake"
    )
    set_tests_properties(driver_${driver_case} PROPERTIES LABELS "driver")
endforeach()

add_test(NAME build_rejects_in_source
    COMMAND ${CMAKE_COMMAND}
        "-DSOURCE_DIR=${PROJECT_SOURCE_DIR}"
        "-DTEST_ROOT=${CMAKE_CURRENT_BINARY_DIR}/build-safety"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/in_source_build_test.cmake"
)
set_tests_properties(build_rejects_in_source PROPERTIES LABELS "build")

add_test(NAME build_guard_nested_directory
    COMMAND ${CMAKE_COMMAND}
        "-DSOURCE_DIR=${PROJECT_SOURCE_DIR}"
        "-DTEST_ROOT=${CMAKE_CURRENT_BINARY_DIR}/build-safety"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/in_source_build_nested_test.cmake"
)
set_tests_properties(build_guard_nested_directory PROPERTIES LABELS "build")

add_test(NAME driver_comparison_counter_checks
    COMMAND ${CMAKE_COMMAND} -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/driver_counter_test.cmake"
)
set_tests_properties(driver_comparison_counter_checks PROPERTIES LABELS "driver")

add_test(NAME driver_file_pipeline
    COMMAND ${CMAKE_COMMAND}
        "-DDRIVER=$<TARGET_FILE:rqe_driver>"
        "-DTEST_ROOT=${CMAKE_CURRENT_BINARY_DIR}/driver-files"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/driver_file_test.cmake"
)
set_tests_properties(driver_file_pipeline PROPERTIES LABELS "driver;storage")

add_test(NAME driver_sorts
    COMMAND ${CMAKE_COMMAND}
        "-DDRIVER=$<TARGET_FILE:rqe_driver>"
        "-DTEST_ROOT=${CMAKE_CURRENT_BINARY_DIR}/driver-sorts"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/driver_sort_test.cmake"
)
set_tests_properties(driver_sorts PROPERTIES LABELS "driver;sort")

add_test(NAME driver_run
    COMMAND ${CMAKE_COMMAND}
        "-DDRIVER=$<TARGET_FILE:rqe_driver>"
        "-DTEST_ROOT=${CMAKE_CURRENT_BINARY_DIR}/driver-run"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/driver_run_test.cmake"
)
set_tests_properties(driver_run PROPERTIES LABELS "driver")

add_test(NAME driver_sql
    COMMAND "${CMAKE_COMMAND}"
        -DDRIVER=$<TARGET_FILE:rqe_driver>
        -DTEST_ROOT=${CMAKE_CURRENT_BINARY_DIR}/driver-sql
        -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/driver_sql_test.cmake"
)
set_tests_properties(driver_sql PROPERTIES LABELS "driver;sql")

# The course test kit compiles adapter/engine as the engine, so every engine source needs a wrapper there.
get_target_property(rqe_sources rqe SOURCES)
string(REPLACE ";" "|" rqe_sources "${rqe_sources}")
add_test(NAME adapter_sources
    COMMAND "${CMAKE_COMMAND}"
        "-DROOT=${PROJECT_SOURCE_DIR}"
        "-DSOURCES=${rqe_sources}"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/adapter_sources_test.cmake"
)
set_tests_properties(adapter_sources PROPERTIES LABELS "adapter")

add_test(NAME driver_tiers
    COMMAND "${CMAKE_COMMAND}"
        -DDRIVER=$<TARGET_FILE:rqe_driver>
        -DTEST_ROOT=${CMAKE_CURRENT_BINARY_DIR}/driver-tiers
        -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/driver_tiers_test.cmake"
)
set_tests_properties(driver_tiers PROPERTIES LABELS "driver;sort;storage")

# Random queries checked against SQLite, which needs Python 3 and skips itself when its sqlite3 module is missing or old.
find_package(Python3 COMPONENTS Interpreter QUIET)
if(Python3_Interpreter_FOUND)
    add_test(NAME sql_oracle
        COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/sql/oracle.py"
            --engine $<TARGET_FILE:rqe_driver> --work "${CMAKE_CURRENT_BINARY_DIR}/sql-oracle" --seed 1 --queries 200
    )
    set_tests_properties(sql_oracle PROPERTIES LABELS "sql;oracle" SKIP_RETURN_CODE 77 TIMEOUT 600)
endif()

add_test(NAME driver_queries
    COMMAND ${CMAKE_COMMAND}
        "-DDRIVER=$<TARGET_FILE:rqe_driver>"
        "-DTEST_ROOT=${CMAKE_CURRENT_BINARY_DIR}/driver-queries"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/driver_query_test.cmake"
)
set_tests_properties(driver_queries PROPERTIES LABELS "driver;queries")

# The make targets the README lists for each feature, run through the top-level Makefile against this build.
# They share this build directory, so the test runs alone, and the slow full-budget sweep is left to run by hand.
find_program(RQE_MAKE_PROGRAM NAMES gmake make)
if(RQE_MAKE_PROGRAM AND NOT WIN32)
    add_test(NAME make_targets
        COMMAND ${CMAKE_COMMAND}
            "-DMAKE_PROGRAM=${RQE_MAKE_PROGRAM}"
            "-DSOURCE_DIR=${PROJECT_SOURCE_DIR}"
            "-DBUILD_DIR=${PROJECT_BINARY_DIR}"
            "-DBUILD_TYPE=$<CONFIG>"
            "-DFIXTURES=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/make_targets"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/make_targets_test.cmake"
    )
    set_tests_properties(make_targets PROPERTIES LABELS "driver;make" RUN_SERIAL TRUE TIMEOUT 3600)
endif()

# Sorts at budgets of a few KiB charge each run for its path, so their spills and merges depend on the temporary directory's length.
# Every test therefore runs with the same short TMPDIR whatever the environment sets, and tests that need another directory set their own.
if(UNIX)
    get_property(rqe_all_tests DIRECTORY PROPERTY TESTS)
    set_property(TEST ${rqe_all_tests} APPEND PROPERTY ENVIRONMENT "TMPDIR=/tmp")
endif()
