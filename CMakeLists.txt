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

include(cmake/CompilerOptions.cmake)

enable_testing()
