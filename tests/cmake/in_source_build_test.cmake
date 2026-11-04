if(NOT DEFINED SOURCE_DIR OR NOT DEFINED TEST_ROOT)
    message(FATAL_ERROR "SOURCE_DIR and TEST_ROOT are required")
endif()

# The guard must run before project() or source inclusion.
# Only its inputs are copied, so a build nested under a source directory cannot recursively copy itself.
# Random directories keep repeated or concurrent test runs independent.
string(RANDOM LENGTH 12 ALPHABET 0123456789abcdef fixture_id)
foreach(path_case IN ITEMS relative absolute normalized)
    set(fixture "${TEST_ROOT}/in-source-${fixture_id}-${path_case}")
    file(MAKE_DIRECTORY "${fixture}/scratch")
    file(COPY "${SOURCE_DIR}/CMakeLists.txt" "${SOURCE_DIR}/Makefile"
        DESTINATION "${fixture}"
    )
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
