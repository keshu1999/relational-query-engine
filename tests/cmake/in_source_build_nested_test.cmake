if(NOT DEFINED SOURCE_DIR OR NOT DEFINED TEST_ROOT)
    message(FATAL_ERROR "SOURCE_DIR and TEST_ROOT are required")
endif()

# Reproduce builds nested under source directories without touching real sources.
get_filename_component(TEST_ROOT "${TEST_ROOT}" ABSOLUTE)
string(RANDOM LENGTH 12 ALPHABET 0123456789abcdef fixture_id)
foreach(source_directory IN ITEMS cmake include src tests)
    set(fixture "${TEST_ROOT}/nested-${fixture_id}-${source_directory}")
    file(MAKE_DIRECTORY
        "${fixture}/cmake" "${fixture}/include" "${fixture}/src" "${fixture}/tests"
    )
    file(COPY "${SOURCE_DIR}/CMakeLists.txt" "${SOURCE_DIR}/Makefile"
        DESTINATION "${fixture}"
    )
    file(WRITE "${fixture}/Test.cpp" "")

    execute_process(
        COMMAND "${CMAKE_COMMAND}"
            "-DSOURCE_DIR=${fixture}"
            "-DTEST_ROOT=${fixture}/${source_directory}/build/tests/build-safety"
            -P "${CMAKE_CURRENT_LIST_DIR}/in_source_build_test.cmake"
        RESULT_VARIABLE result
        OUTPUT_VARIABLE output
        ERROR_VARIABLE error
        TIMEOUT 30
    )
    if(NOT "${result}" STREQUAL "0")
        message(FATAL_ERROR
            "Build-safety test failed with output nested under ${source_directory}\n${output}\n${error}"
        )
    endif()
endforeach()
