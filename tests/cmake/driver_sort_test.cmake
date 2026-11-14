if(NOT DEFINED DRIVER OR NOT DEFINED TEST_ROOT)
    message(FATAL_ERROR "DRIVER and TEST_ROOT are required")
endif()

string(RANDOM LENGTH 16 ALPHABET 0123456789abcdef suffix)
set(work "${TEST_ROOT}/sorts-${suffix}")
file(MAKE_DIRECTORY "${work}")

function(run_sort expected)
    execute_process(COMMAND "${CMAKE_COMMAND}" -E env "TMPDIR=${work}" "${DRIVER}" ${ARGN}
        RESULT_VARIABLE result OUTPUT_VARIABLE output ERROR_VARIABLE error TIMEOUT 120)
    if(NOT "${result}" STREQUAL "${expected}")
        message(FATAL_ERROR "${ARGN}: expected exit ${expected}, got ${result}\n${output}\n${error}")
    endif()
    if(expected EQUAL 0 AND NOT error STREQUAL "")
        message(FATAL_ERROR "${ARGN}: unexpected stderr\n${error}")
    endif()
    string(REPLACE "\r\n" "\n" output "${output}")
    set(last_output "${output}" PARENT_SCOPE)
    set(last_error "${error}" PARENT_SCOPE)
endfunction()

# Every distribution and key form spills under 64 KiB, and the driver checks order and stability itself.
foreach(distribution IN ITEMS random ascending descending duplicates constant nulls)
    foreach(key IN ITEMS single compound)
        run_sort(0 sort 3000 65536 ${distribution} ${key})
        if(NOT last_output MATCHES "distribution=${distribution}\nkey=${key}\n" OR
           NOT last_output MATCHES "rows_output=3000\n" OR
           NOT last_output MATCHES "initial_runs=([2-9]|[1-9][0-9]+)\n" OR
           NOT last_output MATCHES "PASS: sort\n$")
            message(FATAL_ERROR "sort ${distribution} ${key}: did not spill and verify\n${last_output}")
        endif()
    endforeach()
endforeach()

foreach(rows IN ITEMS 0 1 2)
    run_sort(0 sort ${rows} 65536)
    if(NOT last_output MATCHES "rows_output=${rows}\n" OR NOT last_output MATCHES "initial_runs=0\n")
        message(FATAL_ERROR "sort ${rows}: incorrect trivial sort\n${last_output}")
    endif()
endforeach()

# One row beyond the largest in-memory input must leave rows resident and write fewer rows than it sorts.
run_sort(0 sort-sweep 65536 random single 2000)
if(NOT last_output MATCHES "largest_in_memory_rows=([0-9]+)\n")
    message(FATAL_ERROR "sort-sweep did not report its fit boundary\n${last_output}")
endif()
math(EXPR beyond "${CMAKE_MATCH_1} + 1")
if(NOT last_output MATCHES "\n${beyond}\t[1-9][0-9]*\t([0-9]+)\t([1-9][0-9]*)\t" OR NOT CMAKE_MATCH_1 LESS beyond)
    message(FATAL_ERROR "sort-sweep: input just beyond memory was written whole\n${last_output}")
endif()
if(NOT last_output MATCHES "largest_single_merge_rows=[0-9]+\n" OR NOT last_output MATCHES "PASS: sort-sweep\n$")
    message(FATAL_ERROR "sort-sweep did not finish\n${last_output}")
endif()

# A boundary beyond MAX_ROWS is reported as a lower bound rather than as MAX_ROWS itself.
run_sort(0 sort-sweep 65536 random single 40)
if(NOT last_output MATCHES "largest_in_memory_rows=at least 40 \\(raise MAX_ROWS to find it\\)\n" OR
   NOT last_output MATCHES "largest_single_merge_rows=at least 40 \\(raise MAX_ROWS to find it\\)\n" OR
   NOT last_output MATCHES "\n40\t0\t0\t40\t" OR NOT last_output MATCHES "PASS: sort-sweep\n$")
    message(FATAL_ERROR "sort-sweep below its fit boundary\n${last_output}")
endif()

# Each invalid command names its reason in one line.
foreach(case IN ITEMS "sort needs ROWS and MEMORY_BYTES|sort|10"
                      "ROWS must be a whole number, not 'ten'|sort|ten|65536"
                      "MEMORY_BYTES must be a whole number from 1 to 100000000 (MEMORY_SIZE), not '0'|sort|10|0"
                      "MEMORY_BYTES must be a whole number from 1 to 100000000 (MEMORY_SIZE), not '100000001'|sort|10|100000001"
                      "unknown option 'bogus'|sort|10|65536|bogus"
                      "unknown option '500'|sort|10|65536|random|single|500"
                      "sort-sweep needs MEMORY_BYTES|sort-sweep"
                      "MAX_ROWS must be positive|sort-sweep|65536|0"
                      "unknown option 'bogus'|sort-sweep|65536|bogus")
    string(REPLACE "|" ";" fields "${case}")
    list(POP_FRONT fields reason)
    run_sort(2 ${fields})
    string(FIND "${last_error}" "Invalid arguments: ${reason}" position)
    if(NOT position EQUAL 0 OR NOT last_error MATCHES "\nRun Test.exe --help for usage.\n$")
        message(FATAL_ERROR "${fields}: did not report '${reason}'\n${last_error}")
    endif()
endforeach()

# Fan-in is capped by a quarter of the open-file limit, so a low limit adds merge passes to a sort that normally needs none.
if(UNIX)
    execute_process(COMMAND "${CMAKE_COMMAND}" -E env "TMPDIR=${work}" sh -c "ulimit -n 40 && exec \"\$0\" \"\$@\""
                            "${DRIVER}" sort 60000 1048576
        RESULT_VARIABLE result OUTPUT_VARIABLE output ERROR_VARIABLE error TIMEOUT 600)
    string(REPLACE "\r\n" "\n" output "${output}")
    if(NOT result EQUAL 0 OR NOT output MATCHES "intermediate_merges=([2-9]|[1-9][0-9]+)\n" OR NOT output MATCHES "PASS: sort\n$")
        message(FATAL_ERROR "sort under a 40-descriptor limit: exit ${result}\n${output}\n${error}")
    endif()
endif()

# A command whose standard output cannot be written fails instead of reporting success.
if(UNIX)
    foreach(arguments IN ITEMS "sort;3000;65536" "sort" "--help")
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
    message(FATAL_ERROR "Sorts left temporary files behind: ${leftovers}")
endif()
file(REMOVE_RECURSE "${work}")
