cmake_minimum_required(VERSION 3.20)

project(
    relational-query-engine
    VERSION 0.1.0
    DESCRIPTION "A relational database query execution engine built with composable iterators, adaptive external sorting, aggregation, and join operators."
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
    src/operator/scan.cpp
    src/operator/generated_scan.cpp
    src/sort/row_comparator.cpp
    src/sort/merge_sort.cpp
)

target_compile_features(rqe PUBLIC cxx_std_20)

target_include_directories(
    rqe
    PUBLIC
        ${PROJECT_SOURCE_DIR}/include
)

target_link_libraries(
    rqe
    PRIVATE
        rqe_project_options
        rqe_project_warnings
)

enable_testing()
add_subdirectory(tests)
