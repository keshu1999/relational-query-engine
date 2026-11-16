if(NOT DEFINED MAKE_PROGRAM OR NOT DEFINED SOURCE_DIR OR NOT DEFINED BUILD_DIR OR NOT DEFINED FIXTURES)
    message(FATAL_ERROR "MAKE_PROGRAM, SOURCE_DIR, BUILD_DIR and FIXTURES are required")
endif()

# Runs one target through the top-level Makefile against this build, as a user would, and keeps its output.
# A parent make's job settings do not reach the nested one, so the target runs the same way under make test and under ctest.
function(run_target target)
    execute_process(COMMAND "${CMAKE_COMMAND}" -E env --unset=MAKEFLAGS --unset=MFLAGS --unset=MAKELEVEL NO_COLOR=1
                            "${MAKE_PROGRAM}" -C "${SOURCE_DIR}" ${target} "CMAKE=${CMAKE_COMMAND}"
                            "BUILD_DIR=${BUILD_DIR}" "BUILD_TYPE=${BUILD_TYPE}"
        RESULT_VARIABLE result OUTPUT_VARIABLE output ERROR_VARIABLE error TIMEOUT 1800)
    string(REPLACE "\r\n" "\n" output "${output}")
    if(NOT result EQUAL 0 OR output MATCHES "FAIL")
        message(FATAL_ERROR "make ${target}: exit ${result}\n${output}\n${error}")
    endif()
    set(last_output "${output}" PARENT_SCOPE)
endfunction()

# Self-checking commands must print exactly these verdicts, in order.
function(expect_passes target)
    run_target(${target})
    string(REGEX MATCHALL "PASS: [^\n]*" passes "${last_output}")
    if(NOT "${passes}" STREQUAL "${ARGN}")
        message(FATAL_ERROR "make ${target}: expected '${ARGN}', got '${passes}'\n${last_output}")
    endif()
    set(last_output "${last_output}" PARENT_SCOPE)
endfunction()

# The demos over the bundled example data must print their expected rows as one block.
function(expect_rows target)
    run_target(${target})
    file(READ "${FIXTURES}/${target}.txt" expected)
    string(FIND "${last_output}" "${expected}" position)
    if(position EQUAL -1)
        message(FATAL_ERROR "make ${target}: expected rows\n${expected}\nnot found in\n${last_output}")
    endif()
endfunction()

expect_passes(demo-scan "PASS: scan")
expect_passes(demo-sort "PASS: sort")
expect_passes(demo-witness "PASS: witness")

# The file demo refuses an existing destination, so it starts from none and leaves none behind.
set(demo_file "${BUILD_DIR}/file-sort-demo.run")
file(REMOVE "${demo_file}")
expect_passes(demo-file-sort "PASS: file-demo")
if(NOT EXISTS "${demo_file}")
    message(FATAL_ERROR "make demo-file-sort did not write ${demo_file}")
endif()
file(REMOVE "${demo_file}")

expect_rows(demo-run)
expect_rows(demo-joins)
expect_rows(demo-set-ops)

expect_passes(sort-in-memory "PASS: sort")
if(NOT last_output MATCHES "\ninitial_runs=0\n")
    message(FATAL_ERROR "make sort-in-memory wrote runs\n${last_output}")
endif()
expect_passes(sort-spill "PASS: sort")
if(NOT last_output MATCHES "\ninitial_runs=([2-9]|[1-9][0-9]+)\n")
    message(FATAL_ERROR "make sort-spill did not spill\n${last_output}")
endif()
expect_passes(sort-distributions "PASS: sort" "PASS: sort" "PASS: sort" "PASS: sort" "PASS: sort" "PASS: sort")
foreach(distribution IN ITEMS random ascending descending duplicates constant nulls)
    if(NOT last_output MATCHES "distribution=${distribution}\nkey=compound\n")
        message(FATAL_ERROR "make sort-distributions skipped ${distribution}\n${last_output}")
    endif()
endforeach()
expect_passes(sort-coding "PASS: sort" "PASS: sort")
if(NOT last_output MATCHES "offset_coding=on\n.*offset_decided_comparisons=[1-9][0-9]*\n.*offset_coding=off\n.*offset_decided_comparisons=0\n")
    message(FATAL_ERROR "make sort-coding did not compare a coded sort with an uncoded one\n${last_output}")
endif()
expect_passes(sort-sweep "PASS: sort-sweep")
if(NOT last_output MATCHES "largest_in_memory_rows=[0-9]+\n" OR NOT last_output MATCHES "largest_single_merge_rows=[0-9]+\n")
    message(FATAL_ERROR "make sort-sweep did not report both boundaries\n${last_output}")
endif()

expect_passes(query-1 "PASS: query-1")
expect_passes(query-2 "PASS: query-2")
expect_passes(query-3 "PASS: query-3")
expect_passes(query-4 "PASS: query-4")
expect_passes(query-5 "PASS: query-5" "PASS: query-5")
expect_passes(query-6 "PASS: query-6" "PASS: query-6")
expect_passes(queries-spill "PASS: query-1" "PASS: query-2" "PASS: query-3" "PASS: query-4"
                            "PASS: query-5" "PASS: query-5" "PASS: query-6" "PASS: query-6")
