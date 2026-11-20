if(NOT DEFINED DRIVER OR NOT DEFINED TEST_ROOT)
    message(FATAL_ERROR "DRIVER and TEST_ROOT are required")
endif()

string(RANDOM LENGTH 16 ALPHABET 0123456789abcdef suffix)
set(work "${TEST_ROOT}/run-${suffix}")
set(temp "${work}/temp")
file(MAKE_DIRECTORY "${temp}")

file(WRITE "${work}/people.csv"
    "id,name,dept,salary\n3,Cy,eng,120.5\n1,Ann,ops,90\n4,Di,,75\n2,Bo,eng,110\n5,\"Ed, Jr.\",ops,\n")
file(WRITE "${work}/depts.csv" "dept,floor\neng,3\nops,1\nhr,2\n")
file(WRITE "${work}/teams.csv" "dept\nops\nhr\n")
file(WRITE "${work}/units.csv" "dept\neng\nops\nops\n")
file(WRITE "${work}/headerless.csv" "ops\nhr\n")
file(WRITE "${work}/bad.csv" "id,name,dept,salary\n1,Ann,ops,90\nx,Bo,eng,110\n")
set(people "--input;${work}/people.csv;--schema;id:int64,name:string,dept:string?,salary:double?")
set(depts "--join;${work}/depts.csv;--join-schema;dept:string,floor:int64")

function(run_command expected)
    execute_process(COMMAND "${CMAKE_COMMAND}" -E env "TMPDIR=${temp}" "${DRIVER}" run ${ARGN}
        RESULT_VARIABLE result OUTPUT_VARIABLE output ERROR_VARIABLE error TIMEOUT 120)
    if(NOT "${result}" STREQUAL "${expected}")
        message(FATAL_ERROR "run ${ARGN}: expected exit ${expected}, got ${result}\n${output}\n${error}")
    endif()
    string(REPLACE "\r\n" "\n" output "${output}")
    set(last_output "${output}" PARENT_SCOPE)
    set(last_error "${error}" PARENT_SCOPE)
endfunction()

function(expect_output expected)
    run_command(0 ${ARGN})
    if(NOT last_output STREQUAL expected)
        message(FATAL_ERROR "run ${ARGN}: unexpected output\n${last_output}\nexpected\n${expected}")
    endif()
    if(NOT last_error STREQUAL "")
        message(FATAL_ERROR "run ${ARGN}: unexpected stderr\n${last_error}")
    endif()
endfunction()

# The output's lines in sorted order, for results whose row order is unspecified.
function(sorted_lines text result)
    string(REPLACE "\n" ";" lines "${text}")
    list(SORT lines)
    set(${result} "${lines}" PARENT_SCOPE)
endfunction()

function(expect_rejected expected reason)
    run_command(${expected} ${ARGN})
    string(FIND "${last_error}" "${reason}" position)
    if(position EQUAL -1)
        message(FATAL_ERROR "run ${ARGN}: expected '${reason}' in stderr\n${last_error}")
    endif()
endfunction()

# Filters follow SQL three-valued logic, so rows whose condition is unknown drop out.
expect_output("id,name,dept,salary\n3,Cy,eng,120.5\n2,Bo,eng,110\n1,Ann,ops,90\n4,Di,,75\n"
    ${people} --where "salary > 80 or dept is null" --sort "salary desc nulls last")
expect_output("name,salary\nAnn,90\nBo,110\n"
    ${people} --where "not (dept = 'eng') and salary < 100 or id = 2" --sort id --select "name, salary")

# Grouping gives the same groups inside the sort and in a streaming operator, and NULL keys form one group.
foreach(placement IN ITEMS "--group" "--in-stream")
    set(extra "")
    if(placement STREQUAL "--in-stream")
        set(extra "--in-stream")
    endif()
    expect_output("dept,count,mean,max_name\neng,2,115.25,Cy\nops,2,90,\"Ed, Jr.\"\n,1,75,Di\n"
        ${people} --group dept --agg "count(*), avg(salary) as mean, max(name)" ${extra})
    expect_output("id,name,dept,salary\n3,Cy,eng,120.5\n1,Ann,ops,90\n4,Di,,75\n" ${people} --distinct dept ${extra})
endforeach()

expect_output("name,dept,floor\nCy,eng,3\nBo,eng,3\nAnn,ops,1\n\"Ed, Jr.\",ops,1\n"
    ${people} ${depts} --on "dept = dept" --select "name, left.dept, floor")
expect_output("name,floor\nCy,3\nBo,3\nAnn,1\n\"Ed, Jr.\",1\nDi,\n"
    ${people} ${depts} --on "dept = dept" --mode left --select "name, floor")
expect_output("id,name,dept,salary\n4,Di,,75\n" ${people} ${depts} --on "dept = dept" --mode left-anti)
expect_output("dept,floor\nhr,2\n" --input "${work}/depts.csv" --schema "dept:string,floor:int64"
    --join "${work}/people.csv" --join-schema "id:int64,name:string,dept:string?,salary:double?"
    --on "dept = dept" --mode left-anti)
foreach(case IN ITEMS "union|dept\neng\nhr\nops\n" "intersect|dept\nops\n" "except|dept\nhr\n")
    string(REPLACE "|" ";" fields "${case}")
    list(GET fields 0 mode)
    list(GET fields 1 expected)
    expect_output("${expected}" --input "${work}/teams.csv" --schema "dept:string"
        --join "${work}/units.csv" --join-schema "dept:string" --mode ${mode})
endforeach()
expect_output("ops\nhr\n" --input "${work}/headerless.csv" --schema "dept:string" --no-header)

# A hash join gives the merge join's rows in another order, with or without witnesses.
foreach(mode IN ITEMS inner left right full left-semi right-semi left-anti right-anti)
    run_command(0 ${people} ${depts} --on "dept = dept" --mode ${mode})
    sorted_lines("${last_output}" merged)
    foreach(extra IN ITEMS "" "--no-witness")
        run_command(0 ${people} ${depts} --on "dept = dept" --mode ${mode} --hash ${extra})
        sorted_lines("${last_output}" hashed)
        if(NOT hashed STREQUAL merged)
            message(FATAL_ERROR "--hash ${extra} --mode ${mode} gave other rows\n${last_output}")
        endif()
    endforeach()
endforeach()

# Results written to CSV or run files read back unchanged.
foreach(extension IN ITEMS csv run)
    run_command(0 ${people} --sort id --output "${work}/sorted.${extension}")
    if(NOT last_output STREQUAL "" OR NOT EXISTS "${work}/sorted.${extension}")
        message(FATAL_ERROR "run --output ${extension} printed rows or wrote nothing\n${last_output}")
    endif()
    expect_output("id,name,dept,salary\n1,Ann,ops,90\n2,Bo,eng,110\n3,Cy,eng,120.5\n4,Di,,75\n5,\"Ed, Jr.\",ops,\n"
        --input "${work}/sorted.${extension}" --schema "id:int64,name:string,dept:string?,salary:double?")
    expect_rejected(1 "already exists" ${people} --output "${work}/sorted.${extension}")
endforeach()

# A sort far larger than its budget spills runs and still returns every row in order.
set(lines "k,v\n")
foreach(i RANGE 0 2999)
    math(EXPR key "(${i} * 7919) % 3001")
    string(APPEND lines "${key},row-${i}-padding-padding-padding\n")
endforeach()
file(WRITE "${work}/large.csv" "${lines}")
run_command(0 --input "${work}/large.csv" --schema "k:int64,v:string" --sort k --memory 65536 --stats)
string(REGEX MATCHALL "\n" newlines "${last_output}")
list(LENGTH newlines line_count)
if(NOT line_count EQUAL 3001 OR NOT last_output MATCHES "^k,v\n0,row-0-" OR
   NOT last_error MATCHES "initial_runs=([2-9]|[1-9][0-9]+)\n" OR NOT last_error MATCHES "rows_output=3000\n")
    message(FATAL_ERROR "a large sort did not spill or lost rows\n${last_error}")
endif()

# Left and full hash joins whose left keys are partly NULL output padded rows while partitioning, and the CSV writer must not grow past its buffer for them.
set(lines "k,v\n")
foreach(i RANGE 0 2999)
    math(EXPR key "(${i} * 7919) % 3001")
    math(EXPR null_slot "${i} % 13")
    if(null_slot EQUAL 0)
        set(key "")
    endif()
    string(APPEND lines "${key},row-${i}-padding-padding-padding\n")
endforeach()
file(WRITE "${work}/null_keys.csv" "${lines}")
foreach(mode IN ITEMS left full)
    set(null_join --input "${work}/null_keys.csv" --schema "k:int64?,v:string" --join "${work}/null_keys.csv"
        --join-schema "k:int64?,v:string" --on "k = k" --mode ${mode} --memory 65536)
    run_command(0 ${null_join})
    sorted_lines("${last_output}" merged)
    run_command(0 ${null_join} --hash)
    sorted_lines("${last_output}" hashed)
    if(NOT hashed STREQUAL merged)
        message(FATAL_ERROR "a ${mode} hash join with NULL keys gave other rows than the merge join")
    endif()
endforeach()

# A hash join far larger than its budget partitions to run files and gives the merge join's rows.
set(large_join --input "${work}/large.csv" --schema "k:int64,v:string" --join "${work}/large.csv"
    --join-schema "k:int64,v:string" --on "k = k" --mode full --memory 65536 --stats)
run_command(0 ${large_join})
sorted_lines("${last_output}" merged)
run_command(0 ${large_join} --hash)
sorted_lines("${last_output}" hashed)
if(NOT hashed STREQUAL merged OR NOT last_error MATCHES "hash_join_spilled_partitions=[1-9][0-9]*\n" OR
   NOT last_error MATCHES "hash_join_build_rows=3000\n")
    message(FATAL_ERROR "a large hash join did not partition or gave other rows\n${last_error}")
endif()

# --no-offset-coding changes only how many key columns the sort reads, so the rows and comparisons stay the same.
set(lines "g,h,v\n")
foreach(i RANGE 0 2999)
    math(EXPR g "${i} % 13")
    math(EXPR h "(${i} * 7) % 5")
    string(APPEND lines "${g},${h},${i}\n")
endforeach()
file(WRITE "${work}/groups.csv" "${lines}")
set(repeated --input "${work}/groups.csv" --schema "g:int64,h:int64,v:int64" --sort "g, h, v" --memory 65536 --stats)
run_command(0 ${repeated})
set(coded_output "${last_output}")
set(coded_error "${last_error}")
run_command(0 ${repeated} --no-offset-coding)
foreach(field IN ITEMS row_comparisons key_column_comparisons offset_decided_comparisons)
    if(NOT coded_error MATCHES "\n${field}=([0-9]+)\n")
        message(FATAL_ERROR "--stats did not report ${field}\n${coded_error}")
    endif()
    set(coded_${field} "${CMAKE_MATCH_1}")
    if(NOT last_error MATCHES "\n${field}=([0-9]+)\n")
        message(FATAL_ERROR "--stats did not report ${field}\n${last_error}")
    endif()
    set(uncoded_${field} "${CMAKE_MATCH_1}")
endforeach()
if(NOT coded_output STREQUAL last_output OR NOT coded_row_comparisons EQUAL uncoded_row_comparisons OR
   NOT uncoded_offset_decided_comparisons EQUAL 0 OR NOT coded_key_column_comparisons LESS uncoded_key_column_comparisons)
    message(FATAL_ERROR "--no-offset-coding changed more than the key columns read\n${coded_error}\n${last_error}")
endif()

# A sort larger than the cache uses cache-sized runs unless --no-cache-runs is given, and the rows stay the same.
set(lines "g,v\n")
foreach(i RANGE 0 14999)
    math(EXPR g "(${i} * 7919) % 15013")
    string(APPEND lines "${g},${i}\n")
endforeach()
file(WRITE "${work}/large_in_memory.csv" "${lines}")
set(in_memory --input "${work}/large_in_memory.csv" --schema "g:int64,v:int64" --sort g --stats)
run_command(0 ${in_memory})
set(cached_output "${last_output}")
set(cached_error "${last_error}")
run_command(0 ${in_memory} --no-cache-runs)
if(NOT cached_error MATCHES "\ncache_runs=[1-9][0-9]*\n" OR NOT last_error MATCHES "\ncache_runs=0\n" OR
   NOT cached_output STREQUAL last_output)
    message(FATAL_ERROR "--no-cache-runs did not switch cache-sized runs off alone\n${cached_error}\n${last_error}")
endif()

# A sort that spills reads its runs ahead unless --no-read-ahead is given, and the rows and comparisons stay the same.
set(spilling ${in_memory} --memory 262144)
run_command(0 ${spilling})
set(ahead_output "${last_output}")
set(ahead_error "${last_error}")
run_command(0 ${spilling} --no-read-ahead)
foreach(field IN ITEMS row_comparisons bytes_written)
    if(NOT ahead_error MATCHES "\n${field}=([0-9]+)\n")
        message(FATAL_ERROR "--stats did not report ${field}\n${ahead_error}")
    endif()
    set(ahead_${field} "${CMAKE_MATCH_1}")
    if(NOT last_error MATCHES "\n${field}=([0-9]+)\n")
        message(FATAL_ERROR "--stats did not report ${field}\n${last_error}")
    endif()
    set(demand_${field} "${CMAKE_MATCH_1}")
endforeach()
if(NOT ahead_error MATCHES "\nprefetched_blocks=[1-9][0-9]*\n" OR NOT last_error MATCHES "\nread_ahead_buffers=0\n" OR
   NOT last_error MATCHES "\nprefetched_blocks=0\n" OR NOT ahead_output STREQUAL last_output OR
   NOT ahead_row_comparisons EQUAL demand_row_comparisons OR NOT ahead_bytes_written EQUAL demand_bytes_written)
    message(FATAL_ERROR "--no-read-ahead did not switch read-ahead off alone\n${ahead_error}\n${last_error}")
endif()

expect_rejected(2 "unknown flag '--bogus'" ${people} --bogus)
expect_rejected(2 "needs --input and --schema" --input "${work}/people.csv")
expect_rejected(2 "at most one of" ${people} --sort id --group dept --agg "count(*)")
expect_rejected(2 "--agg needs --group" ${people} --agg "count(*)")
expect_rejected(2 "--in-stream needs" ${people} --sort id --in-stream)
expect_rejected(2 "unknown join mode 'sideways'" ${people} ${depts} --on "dept = dept" --mode sideways)
expect_rejected(2 "--hash need --join" ${people} --sort id --hash)
expect_rejected(2 "--where is given twice" ${people} --where "id > 1" --where "id < 4")
file(WRITE "${work}/upper.TSV" "dept\tfloor\neng\t3\n")
expect_output("dept,floor\neng,3\n" --input "${work}/upper.TSV" --schema "dept:string,floor:int64")
expect_rejected(2 "take no key pairs" --input "${work}/teams.csv" --schema "dept:string"
    --join "${work}/units.csv" --join-schema "dept:string" --mode union --on "dept = dept")
expect_rejected(2 "set operations use the merge join" --input "${work}/teams.csv" --schema "dept:string"
    --join "${work}/units.csv" --join-schema "dept:string" --mode union --hash)
expect_rejected(2 "on both sides of the join" ${people} ${depts} --on "dept = dept" --select dept)
expect_rejected(2 "not a valid literal for column salary" ${people} --where "salary = 'x'")
expect_rejected(2 "unknown type 'number'" --input "${work}/people.csv" --schema "id:number")
expect_rejected(2 "--memory must be a whole number from 1 to 100000000" ${people} --memory 0)
expect_rejected(1 "line 3: invalid value 'x' in column id"
    --input "${work}/bad.csv" --schema "id:int64,name:string,dept:string?,salary:double?")
expect_rejected(1 "Cannot open CSV input" --input "${work}/missing.csv" --schema "id:int64")

# A reader that closes the pipe early, as head does, makes a spilling sort fail its next write, and its run files are still removed.
if(UNIX)
    file(GLOB stale "${temp}/rqe-*")
    if(stale)
        file(REMOVE ${stale})
    endif()
    execute_process(COMMAND "${CMAKE_COMMAND}" -E env "TMPDIR=${temp}" sh -c "\"\$0\" \"\$@\" | head -n 1"
                            "${DRIVER}" run --input "${work}/large.csv" --schema "k:int64,v:string" --sort v --memory 65536
        RESULT_VARIABLE result OUTPUT_VARIABLE output ERROR_VARIABLE error TIMEOUT 120)
    file(GLOB leftovers "${temp}/rqe-*")
    if(NOT output STREQUAL "k,v\n" OR leftovers)
        message(FATAL_ERROR "a sort piped into head left run files behind or printed the wrong head\n${output}\n${leftovers}")
    endif()
endif()

# A command whose standard output cannot be written fails instead of reporting success.
if(UNIX)
    foreach(arguments IN ITEMS "run;--input;${work}/large.csv;--schema;k:int64,v:string;--sort;k;--memory;65536")
        execute_process(COMMAND "${CMAKE_COMMAND}" -E env "TMPDIR=${temp}" sh -c "\"\$0\" \"\$@\" 1</dev/null"
                                "${DRIVER}" ${arguments}
            RESULT_VARIABLE result ERROR_VARIABLE error TIMEOUT 120)
        if(NOT result EQUAL 1 OR NOT error MATCHES "Cannot write to standard output")
            message(FATAL_ERROR "${arguments} with unwritable stdout: exit ${result}\n${error}")
        endif()
    endforeach()
endif()

file(GLOB leftovers "${temp}/*")
if(leftovers)
    message(FATAL_ERROR "run left temporary files behind: ${leftovers}")
endif()
file(REMOVE_RECURSE "${work}")
