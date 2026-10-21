add_library(rqe_test_support INTERFACE)
target_include_directories(rqe_test_support INTERFACE ${CMAKE_CURRENT_SOURCE_DIR})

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

# An existing regular file cannot serve as a temporary directory. Override the
# platform temp settings only in this child process; no filesystem changes occur.
add_test(NAME execution_context_explicit_options
    COMMAND ${CMAKE_COMMAND} -E env
        "TMPDIR=${CMAKE_CURRENT_SOURCE_DIR}/CMakeLists.txt"
        "TMP=${CMAKE_CURRENT_SOURCE_DIR}/CMakeLists.txt"
        "TEMP=${CMAKE_CURRENT_SOURCE_DIR}/CMakeLists.txt"
        "TEMPDIR=${CMAKE_CURRENT_SOURCE_DIR}/CMakeLists.txt"
        $<TARGET_FILE:rqe_execution_context_test> --explicit-options-only
)
