if(NOT DEFINED DRIVER OR NOT DEFINED TEST_ROOT)
    message(FATAL_ERROR "DRIVER and TEST_ROOT are required")
endif()

string(RANDOM LENGTH 16 ALPHABET 0123456789abcdef suffix)
set(work "${TEST_ROOT}/sql-${suffix}")
set(temp "${work}/temp")
file(MAKE_DIRECTORY "${temp}")
file(WRITE "${work}/people.csv" "id,name,dept\n1,Ann,ops\n2,Bo,eng\n3,Cy,\n")
set(data "${work}/data")

function(sql expected)
    execute_process(COMMAND "${CMAKE_COMMAND}" -E env "TMPDIR=${temp}" "${DRIVER}" sql --data "${data}" ${ARGN}
        RESULT_VARIABLE result OUTPUT_VARIABLE output ERROR_VARIABLE error INPUT_FILE "${work}/stdin.sql" TIMEOUT 120)
    if(NOT "${result}" STREQUAL "${expected}")
        message(FATAL_ERROR "sql ${ARGN}: expected exit ${expected}, got ${result}\n${output}\n${error}")
    endif()
    string(REPLACE "\r\n" "\n" output "${output}")
    set(last_output "${output}" PARENT_SCOPE)
    set(last_error "${error}" PARENT_SCOPE)
endfunction()

# Statements given with -c run in order, and a script given with -f runs after them.
file(WRITE "${work}/stdin.sql" "")
file(WRITE "${work}/load.sql" "CREATE TABLE people FROM '${work}/people.csv';\n.mode csv\nSELECT name FROM people WHERE dept IS NOT NULL ORDER BY id;\n")
sql(0 -c "CREATE DATABASE d" -c "USE d" -f "${work}/load.sql")
if(NOT last_output STREQUAL "Database d created.\nUsing database d.\nTable people created with 3 rows.\nname\nAnn\nBo\n")
    message(FATAL_ERROR "-c and -f gave the wrong output:\n${last_output}")
endif()

# A dot-command given with -c takes no semicolon, so its last word stays intact.
sql(0 -c "USE d" -c ".mode csv" -c "SELECT id FROM people WHERE name = 'Cy'")
if(NOT last_output STREQUAL "Using database d.\nid\n3\n")
    message(FATAL_ERROR "a dot-command given with -c did not apply:\n${last_output}")
endif()

# A script piped on standard input runs like a file, and a failing statement stops it with exit 1 after the earlier output.
file(WRITE "${work}/stdin.sql" "USE d;\nSELECT COUNT(*) AS n FROM people;\nSELECT nope FROM people;\nSELECT 1;\n")
sql(1)
if(NOT last_output MATCHES "\nn *\n-+\n3 *\n\\(1 row\\)\n$" OR NOT last_error MATCHES "unknown column 'nope'")
    message(FATAL_ERROR "a piped script did not stop at its failing statement:\n${last_output}\n${last_error}")
endif()

# Argument errors exit with 2 before anything runs.
file(WRITE "${work}/stdin.sql" "")
sql(2 --memory 0)
sql(2 --frobnicate)
sql(2 -c)
if(NOT last_error MATCHES "-c needs a value")
    message(FATAL_ERROR "a missing -c value was not reported:\n${last_error}")
endif()
sql(1 -f "${work}/missing.sql")

file(GLOB leftovers "${temp}/rqe-*")
if(leftovers)
    message(FATAL_ERROR "SQL statements left run files behind: ${leftovers}")
endif()
file(REMOVE_RECURSE "${work}")
