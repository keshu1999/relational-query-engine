if(NOT DEFINED DRIVER OR NOT DEFINED TEST_ROOT)
    message(FATAL_ERROR "DRIVER and TEST_ROOT are required")
endif()

# Spilled runs go to the platform temporary directory, so each case runs with its own.
string(RANDOM LENGTH 16 ALPHABET 0123456789abcdef suffix)
set(work "${TEST_ROOT}/queries-${suffix}")
file(MAKE_DIRECTORY "${work}")

function(run_query expected)
    execute_process(COMMAND "${CMAKE_COMMAND}" -E env "TMPDIR=${work}" "${DRIVER}" ${ARGN}
        RESULT_VARIABLE result OUTPUT_VARIABLE output ERROR_VARIABLE error TIMEOUT 120)
    if(NOT "${result}" STREQUAL "${expected}")
        message(FATAL_ERROR "${ARGN}: expected exit ${expected}, got ${result}\n${output}\n${error}")
    endif()
    if(expected EQUAL 0 AND NOT error STREQUAL "")
        message(FATAL_ERROR "${ARGN}: unexpected stderr\n${error}")
    endif()
    if(NOT expected EQUAL 0 AND NOT output STREQUAL "")
        message(FATAL_ERROR "${ARGN}: a failed query printed results\n${output}")
    endif()
    string(REPLACE "\r\n" "\n" output "${output}")
    set(last_output "${output}" PARENT_SCOPE)
    set(last_error "${error}" PARENT_SCOPE)
endfunction()

set(query_5_rows "w\t3\nx\t3\ny\t0\nz\t1\nNULL\t2\nrows_scanned=13\nrows_output=5\n")
set(query_6_rows "w\t1\nx\t2\ny\t0\nz\t1\nNULL\t1\nrows_scanned=13\nrows_output=5\n")
foreach(arguments IN ITEMS "query-5" "query-5;in-stream" "query-5;in-sort"
                           "query-6" "query-6;in-sort" "query-6;in-stream")
    list(GET arguments 0 query)
    run_query(0 ${arguments})
    if(query STREQUAL "query-5")
        set(expected_rows "${query_5_rows}")
    else()
        set(expected_rows "${query_6_rows}")
    endif()
    string(FIND "${last_output}" "${expected_rows}" position)
    if(position EQUAL -1 OR NOT last_output MATCHES "PASS: ${query}\n$")
        message(FATAL_ERROR "${arguments}: incorrect fixture result\n${last_output}")
    endif()
endforeach()

# The driver verifies every fixture row itself, so these checks pin a few distinctive rows and the row counts.
set(join_cases
    "query-1|2\tBea\tjunior\t2\t640\tB\n|9"
    "query-2|3\tCy\tjunior\t3\t540\tD\n|3"
    "query-3|5\tEd\tjunior\tNULL\tNULL\tNULL\n|10"
    "query-4|3\tCy\tjunior\t3\t764\tNULL\t764\tAdvanced DBMS\n|8")
foreach(join_case IN LISTS join_cases)
    string(REPLACE "|" ";" fields "${join_case}")
    list(GET fields 0 query)
    list(GET fields 1 row)
    list(GET fields 2 count)
    run_query(0 ${query})
    string(FIND "${last_output}" "${row}" position)
    if(position EQUAL -1 OR NOT last_output MATCHES "rows_output=${count}\n" OR
       NOT last_output MATCHES "PASS: ${query}\n$")
        message(FATAL_ERROR "${query}: incorrect fixture result\n${last_output}")
    endif()
endforeach()

# Generated inputs far larger than a 64 KiB budget must spill and still verify through their witnesses.
foreach(query IN ITEMS query-1 query-2 query-3 query-4)
    run_query(0 ${query} 5000 65536)
    if(NOT last_output MATCHES "all_sorts_initial_runs=([2-9]|[1-9][0-9]+)\n" OR
       NOT last_output MATCHES "PASS: ${query}\n$")
        message(FATAL_ERROR "${query}: generated input did not spill and verify\n${last_output}")
    endif()
endforeach()
# Sizes where a join's left input holds most of the budget, which once starved its right input or the sort above.
foreach(arguments IN ITEMS "query-1;100;32768" "query-1;200;65536" "query-2;400;32768" "query-3;100;32768"
                           "query-4;125;131072" "query-4;400;131072")
    run_query(0 ${arguments})
endforeach()
# Budgets where every sort spills and a finished sort must leave the memory its siblings need, which rows it kept for a chain once took.
foreach(arguments IN ITEMS "query-1;4000;16384" "query-2;4000;16384" "query-3;4000;16384" "query-4;4000;40960")
    run_query(0 ${arguments})
endforeach()
foreach(query IN ITEMS query-5 query-6)
    run_query(0 ${query} in-sort 20000 65536)
    if(NOT last_output MATCHES "initial_runs=([2-9]|[1-9][0-9]+)\n" OR
       NOT last_output MATCHES "PASS: ${query}\n$")
        message(FATAL_ERROR "${query}: generated input did not spill and verify\n${last_output}")
    endif()
endforeach()

# Each invalid command names its reason in one line.
foreach(case IN ITEMS "query-5 needs ROWS and MEMORY_BYTES together, not just 'bogus'|query-5|bogus"
                      "query-5 needs ROWS and MEMORY_BYTES together, not just '10'|query-5|in-sort|10"
                      "MEMORY_BYTES must be a whole number from 1 to 100000000 (MEMORY_SIZE), not '0'|query-5|in-sort|10|0"
                      "ROWS must be a whole number, not 'ten'|query-6|in-sort|ten|65536"
                      "MEMORY_BYTES must be a whole number from 1 to 100000000 (MEMORY_SIZE), not '100000001'|query-6|in-sort|10|100000001"
                      "query-6 has too many arguments|query-6|in-sort|10|65536|extra"
                      "in-stream and in-sort apply only to query-5 and query-6|query-1|in-sort"
                      "query-2 needs ROWS and MEMORY_BYTES together, not just '10'|query-2|10"
                      "query-4 has too many arguments|query-4|10|65536|extra"
                      "unknown command 'query-7'|query-7")
    string(REPLACE "|" ";" fields "${case}")
    list(POP_FRONT fields reason)
    run_query(2 ${fields})
    string(FIND "${last_error}" "Invalid arguments: ${reason}" position)
    if(NOT position EQUAL 0 OR NOT last_error MATCHES "\nRun Test.exe --help for usage.\n$")
        message(FATAL_ERROR "${fields}: did not report '${reason}'\n${last_error}")
    endif()
endforeach()

# A command whose standard output cannot be written fails instead of reporting success.
if(UNIX)
    foreach(arguments IN ITEMS "query-1" "query-5;in-sort;20000;65536")
        execute_process(COMMAND "${CMAKE_COMMAND}" -E env "TMPDIR=${work}" sh -c "\"\$0\" \"\$@\" 1</dev/null"
                                "${DRIVER}" ${arguments}
            RESULT_VARIABLE result ERROR_VARIABLE error TIMEOUT 120)
        if(NOT result EQUAL 1 OR NOT error MATCHES "Cannot write to standard output")
            message(FATAL_ERROR "${arguments} with unwritable stdout: exit ${result}\n${error}")
        endif()
    endforeach()
endif()

file(GLOB leftovers "${work}/*")
if(leftovers)
    message(FATAL_ERROR "Queries left temporary files behind: ${leftovers}")
endif()
file(REMOVE_RECURSE "${work}")
