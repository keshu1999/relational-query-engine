cmake_minimum_required(VERSION 3.20)

file(REAL_PATH "${CMAKE_SOURCE_DIR}" rqe_source_directory)
file(REAL_PATH "${CMAKE_BINARY_DIR}" rqe_binary_directory)
if(rqe_source_directory STREQUAL rqe_binary_directory)
    message(FATAL_ERROR
        "In-source builds are not supported. Use cmake -S . -B build, "
        "or make with BUILD_DIR pointing outside the source root."
    )
endif()

project(
    relational-query-engine
    VERSION 0.1.0
    DESCRIPTION "A relational query execution engine built from composable iterators: external merge sort, grouping, merge and hash joins, and verifying witnesses."
    LANGUAGES CXX
)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

include(cmake/CompilerOptions.cmake)

add_library(rqe
    src/data/value.cpp
    src/data/schema.cpp
    src/data/row.cpp
    src/execution/execution_context.cpp
    src/execution/interrupt.cpp
    src/execution/memory_budget.cpp
    src/project/execution_options.cpp
    src/operator/scan.cpp
    src/operator/file_scan.cpp
    src/operator/sort.cpp
    src/operator/filter.cpp
    src/operator/in_stream.cpp
    src/operator/merge_join.cpp
    src/operator/hash_join.cpp
    src/operator/witness.cpp
    src/operator/project.cpp
    src/operator/limit.cpp
    src/expression/condition.cpp
    src/expression/parse.cpp
    src/grouping/grouping.cpp
    src/grouping/group_reducer.cpp
    src/sort/row_comparator.cpp
    src/sort/merge_sort.cpp
    src/sort/loser_tree.cpp
    src/sort/key_comparator.cpp
    src/sort/sort_metrics.cpp
    src/storage/row_codec.cpp
    src/storage/tier_run.cpp
    src/storage/disk_quota.cpp
    src/storage/temp_run_file.cpp
    src/storage/run_file.cpp
    src/storage/modeled_device.cpp
    src/storage/result_writer.cpp
    src/storage/csv.cpp
    src/storage/publish_file.cpp
    src/storage/interruptible_io.cpp
    src/operator/csv_scan.cpp
)

target_compile_features(rqe PUBLIC cxx_std_20)

target_include_directories(
    rqe
    PUBLIC
        ${PROJECT_SOURCE_DIR}/include
)

# Merges read ahead on a background thread.
find_package(Threads REQUIRED)

target_link_libraries(
    rqe
    PUBLIC
        Threads::Threads
    PRIVATE
        rqe_project_options
        rqe_project_warnings
)

add_library(rqe_query_plans
    examples/query_plans/university.cpp
    examples/query_plans/grouping_relation.cpp
    examples/query_plans/query_1.cpp
    examples/query_plans/query_2.cpp
    examples/query_plans/query_3.cpp
    examples/query_plans/query_4.cpp
    examples/query_plans/query_5.cpp
    examples/query_plans/query_6.cpp
    examples/query_plans/sort_relation.cpp
    examples/query_plans/pipeline.cpp
)
target_include_directories(rqe_query_plans PUBLIC ${PROJECT_SOURCE_DIR}/examples/query_plans)
target_link_libraries(rqe_query_plans
    PUBLIC rqe
    PRIVATE rqe_project_options rqe_project_warnings
)

add_library(rqe_sql
    src/sql/lexer.cpp
    src/sql/parser.cpp
    src/sql/expression.cpp
    src/sql/operators.cpp
    src/sql/catalog.cpp
    src/sql/csv_schema.cpp
    src/sql/checked_file.cpp
    src/sql/planner.cpp
    src/sql/session.cpp
    src/sql/shell.cpp
    src/sql/statistics.cpp
    src/sql/line_editor.cpp
)
target_link_libraries(rqe_sql
    PUBLIC rqe_query_plans
    PRIVATE rqe_project_options rqe_project_warnings
)

add_executable(rqe_driver Test.cpp)
target_link_libraries(rqe_driver
    PRIVATE rqe_sql rqe_query_plans rqe_project_options rqe_project_warnings
)
set_target_properties(rqe_driver PROPERTIES OUTPUT_NAME Test SUFFIX ".exe")

add_custom_target(run-scan
    COMMAND $<TARGET_FILE:rqe_driver> scan
    DEPENDS rqe_driver
    USES_TERMINAL
    VERBATIM
)

add_custom_target(run-sort
    COMMAND $<TARGET_FILE:rqe_driver> sort
    DEPENDS rqe_driver
    USES_TERMINAL
    VERBATIM
)

add_custom_target(run-witness
    COMMAND $<TARGET_FILE:rqe_driver> witness
    DEPENDS rqe_driver
    USES_TERMINAL
    VERBATIM
)

add_custom_target(run-file-sort
    COMMAND $<TARGET_FILE:rqe_driver> file-demo "${CMAKE_CURRENT_BINARY_DIR}/file-sort-demo.run"
    DEPENDS rqe_driver
    USES_TERMINAL
    VERBATIM
)

# A 64 KiB budget makes 20,000 generated rows spill and merge.
# The sweep shows the in-memory and single-merge transitions.
add_custom_target(run-sort-spill
    COMMAND $<TARGET_FILE:rqe_driver> sort 20000 65536
    DEPENDS rqe_driver
    USES_TERMINAL
    VERBATIM
)
add_custom_target(run-sort-sweep
    COMMAND $<TARGET_FILE:rqe_driver> sort-sweep 1048576
    DEPENDS rqe_driver
    USES_TERMINAL
    VERBATIM
)

# The SQL tour over the bundled example data, on a fresh data folder each run.
add_custom_target(run-demo-sql
    COMMAND "${CMAKE_COMMAND}" -E rm -rf "${CMAKE_BINARY_DIR}/demo-sql-data"
    COMMAND $<TARGET_FILE:rqe_driver> sql --data "${CMAKE_BINARY_DIR}/demo-sql-data" -f "${PROJECT_SOURCE_DIR}/examples/sql/company.sql"
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
    DEPENDS rqe_driver
    USES_TERMINAL
    VERBATIM
)

add_custom_target(run-demo-run
    COMMAND $<TARGET_FILE:rqe_driver> run --input "${PROJECT_SOURCE_DIR}/examples/data/employees.csv"
            --schema "id:int64,name:string,dept:string?,salary:double?" --where "salary is not null"
            --group dept --agg "count(*), avg(salary) as mean_salary"
    DEPENDS rqe_driver
    USES_TERMINAL
    VERBATIM
)

# An in-memory sort at the full budget, the six key distributions with a compound key, and the sweep at the full budget, which is quickest in a Release build.
add_custom_target(run-sort-in-memory
    COMMAND $<TARGET_FILE:rqe_driver> sort 1000 100000000
    DEPENDS rqe_driver
    USES_TERMINAL
    VERBATIM
)
set(distribution_commands)
foreach(distribution IN ITEMS random ascending descending duplicates constant nulls)
    list(APPEND distribution_commands COMMAND $<TARGET_FILE:rqe_driver> sort 50000 1048576 ${distribution} compound)
endforeach()
add_custom_target(run-sort-distributions
    ${distribution_commands}
    DEPENDS rqe_driver
    USES_TERMINAL
    VERBATIM
)
add_custom_target(run-sort-coding
    COMMAND $<TARGET_FILE:rqe_driver> sort 50000 1048576 duplicates compound
    COMMAND $<TARGET_FILE:rqe_driver> sort 50000 1048576 duplicates compound uncoded
    DEPENDS rqe_driver
    USES_TERMINAL
    VERBATIM
)
add_custom_target(run-sort-cache
    COMMAND $<TARGET_FILE:rqe_driver> sort-bench 200000 100000000
    DEPENDS rqe_driver
    USES_TERMINAL
    VERBATIM
)
# Sort's runs fill a 128 KiB SSD tier and overflow to an HDD tier, in demo directories on one drive.
add_custom_target(run-sort-tiers
    COMMAND $<TARGET_FILE:rqe_driver> sort-tiers 20000 65536 --ssd-bytes 131072 --require-both-tiers
    DEPENDS rqe_driver
    USES_TERMINAL
    VERBATIM
)
add_custom_target(run-sort-read-ahead
    COMMAND $<TARGET_FILE:rqe_driver> read-ahead-bench 300000 2000000 random compound ssd
    DEPENDS rqe_driver
    USES_TERMINAL
    VERBATIM
)
add_custom_target(run-sort-sweep-full
    COMMAND $<TARGET_FILE:rqe_driver> sort-sweep 100000000 random single 700000
    DEPENDS rqe_driver
    USES_TERMINAL
    VERBATIM
)

# Every join mode over the employees and departments, and the set operations over two years of office cities.
set(join_commands)
foreach(mode IN ITEMS inner left right full left-semi right-semi left-anti right-anti)
    list(APPEND join_commands
         COMMAND ${CMAKE_COMMAND} -E echo "== ${mode} join"
         COMMAND $<TARGET_FILE:rqe_driver> run --input "${PROJECT_SOURCE_DIR}/examples/data/employees.csv"
                 --schema "id:int64,name:string,dept:string?,salary:double?"
                 --join "${PROJECT_SOURCE_DIR}/examples/data/departments.csv" --join-schema "dept:string,floor:int64"
                 --on "dept = dept" --mode ${mode})
endforeach()
add_custom_target(run-demo-joins
    ${join_commands}
    DEPENDS rqe_driver
    USES_TERMINAL
    VERBATIM
)
# The same eight modes as hash joins of the unsorted inputs, which give the merge joins' rows in another order.
set(hash_join_commands)
foreach(mode IN ITEMS inner left right full left-semi right-semi left-anti right-anti)
    list(APPEND hash_join_commands
         COMMAND ${CMAKE_COMMAND} -E echo "== ${mode} hash join"
         COMMAND $<TARGET_FILE:rqe_driver> run --input "${PROJECT_SOURCE_DIR}/examples/data/employees.csv"
                 --schema "id:int64,name:string,dept:string?,salary:double?"
                 --join "${PROJECT_SOURCE_DIR}/examples/data/departments.csv" --join-schema "dept:string,floor:int64"
                 --on "dept = dept" --mode ${mode} --hash)
endforeach()
add_custom_target(run-demo-hash-joins
    ${hash_join_commands}
    DEPENDS rqe_driver
    USES_TERMINAL
    VERBATIM
)
# A hash join and a sort-merge join of 100,000 by 100,000 generated rows in 4 MB, where the hash join partitions to run files.
add_custom_target(run-join-bench
    COMMAND $<TARGET_FILE:rqe_driver> join-bench 100000 4000000
    DEPENDS rqe_driver
    USES_TERMINAL
    VERBATIM
)
set(set_commands)
foreach(mode IN ITEMS intersect union except)
    list(APPEND set_commands
         COMMAND ${CMAKE_COMMAND} -E echo "== ${mode}"
         COMMAND $<TARGET_FILE:rqe_driver> run --input "${PROJECT_SOURCE_DIR}/examples/data/offices_2025.csv"
                 --schema "city:string" --join "${PROJECT_SOURCE_DIR}/examples/data/offices_2026.csv"
                 --join-schema "city:string" --mode ${mode})
endforeach()
add_custom_target(run-demo-set-ops
    ${set_commands}
    DEPENDS rqe_driver
    USES_TERMINAL
    VERBATIM
)

# The example queries on generated data under budgets small enough that every sort spills and merges.
add_custom_target(run-queries-spill
    COMMAND $<TARGET_FILE:rqe_driver> query-1 4000 32768
    COMMAND $<TARGET_FILE:rqe_driver> query-2 4000 32768
    COMMAND $<TARGET_FILE:rqe_driver> query-3 4000 32768
    COMMAND $<TARGET_FILE:rqe_driver> query-4 4000 65536
    COMMAND $<TARGET_FILE:rqe_driver> query-5 in-sort 20000 65536
    COMMAND $<TARGET_FILE:rqe_driver> query-5 in-stream 20000 65536
    COMMAND $<TARGET_FILE:rqe_driver> query-6 in-sort 20000 65536
    COMMAND $<TARGET_FILE:rqe_driver> query-6 in-stream 20000 65536
    DEPENDS rqe_driver
    USES_TERMINAL
    VERBATIM
)

foreach(query IN ITEMS 1 2 3 4)
    add_custom_target(run-query-${query}
        COMMAND $<TARGET_FILE:rqe_driver> query-${query}
        DEPENDS rqe_driver
        USES_TERMINAL
        VERBATIM
    )
endforeach()

foreach(query IN ITEMS 5 6)
    add_custom_target(run-query-${query}
        COMMAND $<TARGET_FILE:rqe_driver> query-${query} in-stream
        COMMAND $<TARGET_FILE:rqe_driver> query-${query} in-sort
        DEPENDS rqe_driver
        USES_TERMINAL
        VERBATIM
    )
endforeach()

enable_testing()
add_subdirectory(tests)
