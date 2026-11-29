if(NOT DEFINED DRIVER OR NOT DEFINED TEST_ROOT)
    message(FATAL_ERROR "DRIVER and TEST_ROOT are required")
endif()

string(RANDOM LENGTH 16 ALPHABET 0123456789abcdef suffix)
set(work "${TEST_ROOT}/tiers-${suffix}")
file(MAKE_DIRECTORY "${work}/temp" "${work}/ssd" "${work}/hdd")
file(WRITE "${work}/ssd/keep" "x")
file(WRITE "${work}/hdd/keep" "x")

function(tiers expected)
    execute_process(COMMAND "${CMAKE_COMMAND}" -E env "TMPDIR=${work}/temp" "${DRIVER}" sort-tiers ${ARGN}
        RESULT_VARIABLE result OUTPUT_VARIABLE output ERROR_VARIABLE error TIMEOUT 300)
    if(NOT "${result}" STREQUAL "${expected}")
        message(FATAL_ERROR "sort-tiers ${ARGN}: expected exit ${expected}, got ${result}\n${output}\n${error}")
    endif()
    set(last_output "${output}" PARENT_SCOPE)
    set(last_error "${error}" PARENT_SCOPE)
endfunction()

# With the SSD disabled every run goes to the HDD, and the SSD carries nothing.
tiers(0 20000 65536 --ssd-bytes 0)
if(NOT last_output MATCHES "\nssd_bytes_written=0\n" OR last_output MATCHES "\nhdd_bytes_written=0\n")
    message(FATAL_ERROR "an HDD-only sort did not keep its runs off the SSD\n${last_output}")
endif()

# A sort that fits in memory touches neither tier.
tiers(0 1000 1048576)
if(NOT last_output MATCHES "\ninitial_runs=0\n" OR NOT last_output MATCHES "\nssd_bytes_written=0\n" OR
   NOT last_output MATCHES "\nhdd_bytes_written=0\n")
    message(FATAL_ERROR "an in-memory sort used a tier\n${last_output}")
endif()

# Given directories keep their unrelated files and hold nothing else once the sort ends.
tiers(0 20000 65536 --ssd-bytes 131072 --ssd-dir "${work}/ssd" --hdd-dir "${work}/hdd" --require-both-tiers)
foreach(root IN ITEMS ssd hdd)
    file(GLOB left "${work}/${root}/*")
    if(NOT left STREQUAL "${work}/${root}/keep")
        message(FATAL_ERROR "the ${root} directory did not end with only its own file: ${left}")
    endif()
endforeach()

# The demo check fails when the runs could not reach both tiers, and argument errors exit with 2.
tiers(1 1000 1048576 --require-both-tiers)
if(NOT last_error MATCHES "did not use both tiers")
    message(FATAL_ERROR "the demo check did not explain a single-tier sort\n${last_error}")
endif()
tiers(2 20000 65536 --ssd-bytes x)
tiers(2 20000 65536 --ssd-dir "${work}/ssd")
tiers(2 20000 65536 --frobnicate)

# The owned demo directories are removed, so the temporary directory ends as it began.
file(GLOB leftovers "${work}/temp/*")
if(leftovers)
    message(FATAL_ERROR "sort-tiers left files in the temporary directory: ${leftovers}")
endif()
file(REMOVE_RECURSE "${work}")
