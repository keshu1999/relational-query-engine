if(NOT DEFINED SOURCE_DIR OR NOT DEFINED TEST_ROOT)
    message(FATAL_ERROR "SOURCE_DIR and TEST_ROOT are required")
endif()

# Configure disposable copies, never the real source tree. Random directories
# also keep repeated/concurrent test runs independent; artifacts stay in build/.
string(RANDOM LENGTH 12 ALPHABET 0123456789abcdef fixture_id)
foreach(path_case IN ITEMS relative absolute normalized)
    set(fixture "${TEST_ROOT}/in-source-${fixture_id}-${path_case}")
    file(MAKE_DIRECTORY "${fixture}/scratch")
    foreach(entry IN ITEMS CMakeLists.txt Makefile Test.cpp cmake include src tests)
        file(COPY "${SOURCE_DIR}/${entry}" DESTINATION "${fixture}")
    endforeach()
    file(SHA256 "${fixture}/Makefile" original_hash)

    if(path_case STREQUAL "relative")
        set(binary_path ".")
    elseif(path_case STREQUAL "absolute")
        set(binary_path "${fixture}")
    else()
        set(binary_path "scratch/..")
    endif()
    execute_process(
        COMMAND "${CMAKE_COMMAND}" -S . -B "${binary_path}" -G "Unix Makefiles"
        WORKING_DIRECTORY "${fixture}"
        RESULT_VARIABLE result
        OUTPUT_VARIABLE output
        ERROR_VARIABLE error
        TIMEOUT 30
    )
    file(SHA256 "${fixture}/Makefile" actual_hash)
    if(NOT original_hash STREQUAL actual_hash)
        message(FATAL_ERROR "${path_case}: configuration overwrote the handwritten Makefile")
    endif()
    if("${result}" STREQUAL "0" OR NOT error MATCHES "In-source builds are not supported")
        message(FATAL_ERROR "${path_case}: expected the in-source guard\n${output}\n${error}")
    endif()
endforeach()
