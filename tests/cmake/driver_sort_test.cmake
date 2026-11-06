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

foreach(arguments IN ITEMS "sort;10" "sort;ten;65536" "sort;10;0" "sort;10;100000001" "sort;10;65536;bogus"
                           "sort;10;65536;random;single;500" "sort-sweep" "sort-sweep;65536;0" "sort-sweep;65536;bogus")
    run_sort(2 ${arguments})
    if(NOT last_error MATCHES "Usage: Test.exe")
        message(FATAL_ERROR "${arguments}: invalid arguments did not report usage\n${last_error}")
    endif()
endforeach()

file(GLOB leftovers "${work}/*")
if(leftovers)
    message(FATAL_ERROR "Sorts left temporary files behind: ${leftovers}")
endif()
file(REMOVE_RECURSE "${work}")
