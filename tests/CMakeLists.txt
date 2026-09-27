add_executable(rqe_value_test unit/value_test.cpp)

target_link_libraries(rqe_value_test
    PRIVATE
        rqe
        rqe_project_options
        rqe_project_warnings
)

add_test(NAME value COMMAND rqe_value_test)
