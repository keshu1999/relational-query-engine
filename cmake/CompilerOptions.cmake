add_library(rqe_project_options INTERFACE)

target_compile_features(rqe_project_options INTERFACE cxx_std_20)

add_library(rqe_project_warnings INTERFACE)

if(MSVC)
    target_compile_options(rqe_project_warnings INTERFACE /W4 /permissive-)
else()
    target_compile_options(
        rqe_project_warnings
        INTERFACE
            -Wall
            -Wextra
            -Wpedantic
    )
endif()
