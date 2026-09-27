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
