include("${CMAKE_CURRENT_LIST_DIR}/check_sort_counters.cmake")

# Child invocations deliberately feed good and bad reports to the same checker the driver tests use.
# The parent verifies failure reasons, not just exit codes.
if(DEFINED CASE)
    if(CASE STREQUAL "equal")
        check_sort_counters("row_comparisons=7\nkey_column_comparisons=7\noffset_decided_comparisons=0\n")
    elseif(CASE STREQUAL "coded")
        check_sort_counters("row_comparisons=7\nkey_column_comparisons=5\noffset_decided_comparisons=2\n")
    elseif(CASE STREQUAL "mismatch")
        check_sort_counters("row_comparisons=7\nkey_column_comparisons=8\noffset_decided_comparisons=0\n")
    elseif(CASE STREQUAL "zero")
        check_sort_counters("row_comparisons=0\nkey_column_comparisons=0\noffset_decided_comparisons=0\n")
    elseif(CASE STREQUAL "missing")
        check_sort_counters("row_comparisons=7\n")
    else()
        message(FATAL_ERROR "Unknown counter test case")
    endif()
    return()
endif()

foreach(counter_case IN ITEMS equal coded mismatch zero missing)
    execute_process(
        COMMAND "${CMAKE_COMMAND}" "-DCASE=${counter_case}" -P "${CMAKE_CURRENT_LIST_FILE}"
        RESULT_VARIABLE result
        OUTPUT_VARIABLE output
        ERROR_VARIABLE error
        TIMEOUT 10
    )
    if(counter_case STREQUAL "equal" OR counter_case STREQUAL "coded")
        if(NOT "${result}" STREQUAL "0")
            message(FATAL_ERROR "${counter_case}: accounted positive counters rejected\n${output}\n${error}")
        endif()
    else()
        if(counter_case STREQUAL "mismatch")
            set(expected_error "Single-key sort comparison counts must match")
        else()
            set(expected_error "Sort demo must report positive comparison counts")
        endif()
        if("${result}" STREQUAL "0" OR NOT error MATCHES "${expected_error}")
            message(FATAL_ERROR "${counter_case}: expected counter rejection\n${output}\n${error}")
        endif()
    endif()
endforeach()
