# The course test kit compiles adapter/engine as the engine, so every source of the engine library needs a wrapper there.
# Each wrapper must include its source, and no wrapper may name a file the library no longer has.
# A script run with -P gets old policies unless it names a version, and IN_LIST needs the newer ones.
cmake_minimum_required(VERSION 3.20)
if(NOT DEFINED ROOT OR NOT DEFINED SOURCES)
    message(FATAL_ERROR "ROOT and SOURCES are required")
endif()

# The sources arrive joined by | so that a list survives the command line.
string(REPLACE "|" ";" sources "${SOURCES}")
set(expected)
foreach(source IN LISTS sources)
    if(NOT source MATCHES "^src/([^/]+)/([^/]+)\\.cpp$")
        continue()
    endif()
    set(wrapper "${CMAKE_MATCH_1}_${CMAKE_MATCH_2}.cpp")
    list(APPEND expected "${wrapper}")
    if(NOT EXISTS "${ROOT}/adapter/engine/${wrapper}")
        message(FATAL_ERROR "${source} has no adapter/engine/${wrapper}, so the test kit would not compile it")
    endif()
    file(READ "${ROOT}/adapter/engine/${wrapper}" text)
    string(FIND "${text}" "#include \"../../${source}\"" found)
    if(found EQUAL -1)
        message(FATAL_ERROR "adapter/engine/${wrapper} does not include ${source}")
    endif()
endforeach()

file(GLOB wrappers RELATIVE "${ROOT}/adapter/engine" "${ROOT}/adapter/engine/*.cpp")
foreach(wrapper IN LISTS wrappers)
    if(NOT wrapper IN_LIST expected)
        message(FATAL_ERROR "adapter/engine/${wrapper} wraps no source of the engine library")
    endif()
endforeach()
