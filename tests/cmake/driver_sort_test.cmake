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

# Every written and resident row is counted once, the listed run sizes add up to the reported sums, and comparisons stay within ceiling times log2(N!).
function(check_sort_report label rows ceiling)
    foreach(field IN ITEMS in_memory_rows initial_runs summed_run_rows summed_run_bytes comparisons_per_log2_factorial)
        if(NOT last_output MATCHES "\n${field}=([0-9]+(\\.[0-9]+)?)\n")
            message(FATAL_ERROR "${label}: ${field} is missing\n${last_output}")
        endif()
        set(${field} "${CMAKE_MATCH_1}")
    endforeach()
    foreach(measure IN ITEMS rows bytes)
        if(NOT last_output MATCHES "\ninitial_run_${measure}=([0-9,]*)\n")
            message(FATAL_ERROR "${label}: initial_run_${measure} is missing\n${last_output}")
        endif()
        string(REPLACE "," ";" sizes "${CMAKE_MATCH_1}")
        list(LENGTH sizes count)
        set(total 0)
        foreach(size IN LISTS sizes)
            math(EXPR total "${total} + ${size}")
        endforeach()
        if(NOT count EQUAL initial_runs OR NOT total EQUAL summed_run_${measure})
            message(FATAL_ERROR "${label}: ${count} listed runs totaling ${total} ${measure} do not match the reported sums\n${last_output}")
        endif()
    endforeach()
    math(EXPR counted "${summed_run_rows} + ${in_memory_rows}")
    if(NOT counted EQUAL rows)
        message(FATAL_ERROR "${label}: ${counted} written and resident rows for ${rows} input rows\n${last_output}")
    endif()
    if(comparisons_per_log2_factorial GREATER ceiling)
        message(FATAL_ERROR "${label}: comparisons are ${comparisons_per_log2_factorial} times log2(N!), above ${ceiling}\n${last_output}")
    endif()
endfunction()

# Keys already in order take about one comparison per row, far below log2(N!), and other keys stay close to it.
# Far beyond memory, merges are few-way and every tree level costs a whole comparison, so other keys get a looser bound there.
function(comparison_ceilings distribution near far)
    if(distribution MATCHES "^(ascending|descending|constant)$")
        set(${near} 0.15 PARENT_SCOPE)
        set(${far} 0.15 PARENT_SCOPE)
    else()
        set(${near} 1.15 PARENT_SCOPE)
        set(${far} 1.25 PARENT_SCOPE)
    endif()
endfunction()

# Every distribution and key form spills under 64 KiB, and the driver checks order and stability itself.
foreach(distribution IN ITEMS random ascending descending duplicates constant nulls)
    comparison_ceilings(${distribution} ceiling far_ceiling)
    foreach(key IN ITEMS single compound)
        run_sort(0 sort 3000 65536 ${distribution} ${key})
        if(NOT last_output MATCHES "distribution=${distribution}\nkey=${key}\n" OR
           NOT last_output MATCHES "rows_output=3000\n" OR
           NOT last_output MATCHES "initial_runs=([2-9]|[1-9][0-9]+)\n" OR
           NOT last_output MATCHES "PASS: sort\n$")
            message(FATAL_ERROR "sort ${distribution} ${key}: did not spill and verify\n${last_output}")
        endif()
        check_sort_report("sort 3000 65536 ${distribution} ${key}" 3000 ${ceiling})

        # The bound also holds entirely in memory at the full budget, across many runs, and with input many times the budget, where runs merge early.
        foreach(size IN ITEMS "2000;100000000;${ceiling}" "50000;1048576;${ceiling}" "10000;32768;${far_ceiling}"
                              "50000;65536;${far_ceiling}")
            list(GET size 0 rows)
            list(GET size 1 budget)
            list(GET size 2 bound)
            run_sort(0 sort ${rows} ${budget} ${distribution} ${key})
            if(NOT last_output MATCHES "PASS: sort\n$")
                message(FATAL_ERROR "sort ${rows} ${budget} ${distribution} ${key}: did not verify\n${last_output}")
            endif()
            check_sort_report("sort ${rows} ${budget} ${distribution} ${key}" ${rows} ${bound})
        endforeach()
    endforeach()
endforeach()

function(report_field output field variable)
    if(NOT output MATCHES "\n${field}=([0-9]+)\n")
        message(FATAL_ERROR "${field} is missing\n${output}")
    endif()
    set(${variable} "${CMAKE_MATCH_1}" PARENT_SCOPE)
endfunction()

# Offset-value coding changes only how many key columns a sort reads, in memory, spilling, and far beyond memory.
# Both sorts share one temporary directory, so their run paths, and with them their spills, are the same length.
foreach(case IN ITEMS "2000;100000000;duplicates;compound" "3000;65536;duplicates;single" "20000;65536;nulls;compound"
                      "50000;1048576;duplicates;compound" "10000;32768;duplicates;compound")
    list(GET case 0 rows)
    list(GET case 1 budget)
    list(GET case 2 distribution)
    list(GET case 3 key)
    set(label "sort ${rows} ${budget} ${distribution} ${key}")
    run_sort(0 sort ${rows} ${budget} ${distribution} ${key})
    set(coded "${last_output}")
    run_sort(0 sort ${rows} ${budget} ${distribution} ${key} uncoded)
    set(uncoded "${last_output}")
    if(NOT coded MATCHES "offset_coding=on\n" OR NOT uncoded MATCHES "offset_coding=off\n" OR
       NOT coded MATCHES "PASS: sort\n$" OR NOT uncoded MATCHES "PASS: sort\n$")
        message(FATAL_ERROR "${label}: coded and uncoded sorts did not both verify\n${coded}\n${uncoded}")
    endif()
    foreach(field IN ITEMS row_comparisons key_column_comparisons offset_decided_comparisons initial_runs
                           intermediate_merges bytes_written)
        report_field("${coded}" ${field} coded_${field})
        report_field("${uncoded}" ${field} uncoded_${field})
    endforeach()
    foreach(field IN ITEMS row_comparisons initial_runs intermediate_merges bytes_written)
        if(NOT coded_${field} EQUAL uncoded_${field})
            message(FATAL_ERROR "${label}: coding changed ${field} from ${uncoded_${field}} to ${coded_${field}}\n${coded}")
        endif()
    endforeach()
    if(NOT uncoded_offset_decided_comparisons EQUAL 0 OR
       NOT coded_key_column_comparisons LESS uncoded_key_column_comparisons)
        message(FATAL_ERROR "${label}: coding saved no key column reads\n${coded}\n${uncoded}")
    endif()
endforeach()

# Cache-sized runs apply to batches larger than the cache and change neither the rows nor the verification.
run_sort(0 sort 30000 100000000 random single)
set(cached "${last_output}")
run_sort(0 sort 30000 100000000 random single uncached)
if(NOT cached MATCHES "cache_size_runs=on\n" OR NOT cached MATCHES "\ncache_runs=[1-9][0-9]*\n" OR
   NOT last_output MATCHES "cache_size_runs=off\n" OR NOT last_output MATCHES "\ncache_runs=0\n" OR
   NOT cached MATCHES "rows_output=30000\n" OR NOT last_output MATCHES "rows_output=30000\n" OR
   NOT cached MATCHES "PASS: sort\n$" OR NOT last_output MATCHES "PASS: sort\n$")
    message(FATAL_ERROR "sort 30000 100000000: cache-sized runs were not used exactly when enabled\n${cached}\n${last_output}")
endif()
run_sort(0 sort-bench 20000 100000000)
if(NOT last_output MATCHES "cache_size_runs=compared\n" OR NOT last_output MATCHES "\ncache_runs=[1-9][0-9]*\n" OR
   NOT last_output MATCHES "median_ms_cached=" OR
   NOT last_output MATCHES "PASS: sort-bench\n$")
    message(FATAL_ERROR "sort-bench did not compare cache-sized runs with whole batches\n${last_output}")
endif()

# Read-ahead changes only the size of the merge buffers and how long inputs wait, so both ways report the same counts.
# Its spares come out of the buffers' planned memory, so peak memory never rises.
# Each run's first block is read on demand and most later blocks are read ahead, through intermediate merges and chains alike.
foreach(case IN ITEMS "120000;4194304;random;single" "40000;262144;duplicates;compound" "60000;1048576;ascending;single")
    list(GET case 0 rows)
    list(GET case 1 budget)
    list(GET case 2 distribution)
    list(GET case 3 key)
    set(label "sort ${rows} ${budget} ${distribution} ${key}")
    run_sort(0 sort ${rows} ${budget} ${distribution} ${key})
    set(ahead "${last_output}")
    run_sort(0 sort ${rows} ${budget} ${distribution} ${key} synchronous)
    set(demand "${last_output}")
    if(NOT ahead MATCHES "read_ahead=on\n" OR NOT demand MATCHES "read_ahead=off\n" OR
       NOT ahead MATCHES "PASS: sort\n$" OR NOT demand MATCHES "PASS: sort\n$")
        message(FATAL_ERROR "${label}: sorts with and without read-ahead did not both verify\n${ahead}\n${demand}")
    endif()
    foreach(field IN ITEMS rows_output row_comparisons key_column_comparisons initial_runs intermediate_merges final_fan_in
                           chained_runs bytes_read bytes_written peak_accounted_bytes read_ahead_buffers demand_blocks
                           prefetched_blocks)
        report_field("${ahead}" ${field} ahead_${field})
        report_field("${demand}" ${field} demand_${field})
    endforeach()
    foreach(field IN ITEMS rows_output row_comparisons key_column_comparisons initial_runs intermediate_merges final_fan_in
                           chained_runs bytes_read bytes_written)
        if(NOT ahead_${field} EQUAL demand_${field})
            message(FATAL_ERROR "${label}: read-ahead changed ${field} from ${demand_${field}} to ${ahead_${field}}\n${ahead}")
        endif()
    endforeach()
    math(EXPR runs_read "${ahead_initial_runs} + ${ahead_intermediate_merges}")
    if(ahead_peak_accounted_bytes GREATER demand_peak_accounted_bytes OR ahead_read_ahead_buffers EQUAL 0 OR
       ahead_demand_blocks LESS runs_read OR NOT ahead_prefetched_blocks GREATER ahead_demand_blocks OR
       NOT demand_read_ahead_buffers EQUAL 0 OR NOT demand_prefetched_blocks EQUAL 0 OR NOT demand_demand_blocks EQUAL 0)
        message(FATAL_ERROR "${label}: read-ahead raised peak memory, read most blocks on demand, or ran when off\n${ahead}\n${demand}")
    endif()
endforeach()
run_sort(0 read-ahead-bench 60000 1048576 random single ssd)
if(NOT last_output MATCHES "read_ahead=compared\ndevice=ssd\n" OR NOT last_output MATCHES "\nprefetched_blocks=[1-9][0-9]*\n" OR
   NOT last_output MATCHES "median_ms_read_ahead=" OR NOT last_output MATCHES "PASS: read-ahead-bench\n$")
    message(FATAL_ERROR "read-ahead-bench did not compare read-ahead with reads on demand\n${last_output}")
endif()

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
                      "unknown option 'bogus'|sort-sweep|65536|bogus"
                      "sort-bench needs ROWS and MEMORY_BYTES|sort-bench|10"
                      "unknown option 'uncached'|sort-bench|20000|100000000|uncached"
                      "unknown option 'synchronous'|sort-bench|20000|100000000|synchronous"
                      "unknown option 'ssd'|sort-bench|20000|100000000|ssd"
                      "read-ahead-bench needs ROWS and MEMORY_BYTES|read-ahead-bench|10"
                      "unknown option 'synchronous'|read-ahead-bench|20000|1048576|synchronous")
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
