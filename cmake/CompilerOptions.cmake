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

# GCC 12 reports -Wrestrict on ordinary std::string concatenation in optimized builds (GCC bug 105329, fixed in GCC 13).
if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU" AND CMAKE_CXX_COMPILER_VERSION VERSION_GREATER_EQUAL 12 AND
   CMAKE_CXX_COMPILER_VERSION VERSION_LESS 13)
    target_compile_options(rqe_project_warnings INTERFACE -Wno-restrict)
endif()
