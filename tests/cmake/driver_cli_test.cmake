if(NOT DEFINED DRIVER OR NOT DEFINED CASE)
    message(FATAL_ERROR "DRIVER and CASE are required")
endif()

include("${CMAKE_CURRENT_LIST_DIR}/check_sort_counters.cmake")

# The demo's twenty rows in input order, and sorted by key with tied rows in input order.
set(input_rows "7\tseven-first\n3\tthree-first\n9\tnine\n1\tone-first\n3\tthree-second\n5\tfive-first\n"
    "1\tone-second\n8\teight\n3\tthree-third\n2\ttwo\n6\tsix-first\n4\tfour\n6\tsix-second\n10\tten\n"
    "1\tone-third\n7\tseven-second\n12\ttwelve\n0\tzero\n11\televen\n5\tfive-second\n")
set(sorted_rows "0\tzero\n1\tone-first\n1\tone-second\n1\tone-third\n2\ttwo\n3\tthree-first\n"
    "3\tthree-second\n3\tthree-third\n4\tfour\n5\tfive-first\n5\tfive-second\n6\tsix-first\n"
    "6\tsix-second\n7\tseven-first\n7\tseven-second\n8\teight\n9\tnine\n10\tten\n11\televen\n12\ttwelve\n")
string(CONCAT input_rows ${input_rows})
string(CONCAT sorted_rows ${sorted_rows})
set(error_tail "\nRun Test.exe --help for usage.\n")

set(args)
set(expected_exit 0)
set(expected_mode sort)
if(CASE STREQUAL "scan" OR CASE STREQUAL "sort" OR CASE STREQUAL "witness")
    list(APPEND args "${CASE}")
    set(expected_mode "${CASE}")
elseif(CASE STREQUAL "help")
    list(APPEND args --help)
elseif(CASE STREQUAL "unknown")
    list(APPEND args not-a-command)
    set(expected_exit 2)
    set(expected_reason "unknown command 'not-a-command'")
elseif(CASE STREQUAL "extra")
    list(APPEND args sort unexpected)
    set(expected_exit 2)
    set(expected_reason "sort needs ROWS and MEMORY_BYTES")
elseif(CASE STREQUAL "witness_extra")
    list(APPEND args witness unexpected)
    set(expected_exit 2)
    set(expected_reason "witness takes no arguments")
elseif(NOT CASE STREQUAL "default")
    message(FATAL_ERROR "Unknown test case: ${CASE}")
endif()

execute_process(COMMAND "${DRIVER}" ${args}
    RESULT_VARIABLE result
    OUTPUT_VARIABLE output
    ERROR_VARIABLE error
    TIMEOUT 10
)
if(NOT "${result}" STREQUAL "${expected_exit}")
    message(FATAL_ERROR "Expected exit ${expected_exit}, got ${result}\n${output}\n${error}")
endif()

if(expected_exit EQUAL 2)
    # An invalid command names its reason on stderr and points to --help instead of printing the whole usage.
    string(FIND "${error}" "Invalid arguments: ${expected_reason}" position)
    if(NOT position EQUAL 0 OR NOT error MATCHES "${error_tail}$" OR NOT output STREQUAL "")
        message(FATAL_ERROR "Invalid command must report its reason to stderr only\n${output}\n${error}")
    endif()
elseif(CASE STREQUAL "help")
    if(NOT output MATCHES "Usage: Test.exe" OR NOT error STREQUAL "")
        message(FATAL_ERROR "Help output missing or unexpected stderr\n${output}\n${error}")
    endif()
else()
    string(REPLACE "\r\n" "\n" output "${output}")
    if(expected_mode STREQUAL "scan")
        set(expected_rows "mode=scan\n${input_rows}")
        if(NOT output MATCHES "row_comparisons=0\nkey_column_comparisons=0\n")
            message(FATAL_ERROR "Scan demo unexpectedly counted comparisons\n${output}")
        endif()
    else()
        set(expected_rows "mode=${expected_mode}\n${sorted_rows}")
        check_sort_counters("${output}")
    endif()
    string(FIND "${output}" "${expected_rows}rows_scanned=20\nrows_output=20\n" rows_position)
    if(NOT rows_position EQUAL 0 OR NOT error STREQUAL "" OR
       NOT output MATCHES "PASS: ${expected_mode}\n$")
        message(FATAL_ERROR "Incorrect demo output\n${output}\n${error}")
    endif()
endif()
