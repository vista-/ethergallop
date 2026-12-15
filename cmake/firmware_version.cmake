execute_process(COMMAND "${CMAKE_COMMAND}" -E env GIT_CONFIG_GLOBAL=
    git describe --tags --exact-match HEAD
    RESULT_VARIABLE tag_result
    OUTPUT_VARIABLE version
    OUTPUT_STRIP_TRAILING_WHITESPACE
    ERROR_QUIET)

if(NOT tag_result STREQUAL "0")
    execute_process(COMMAND "${CMAKE_COMMAND}" -E env GIT_CONFIG_GLOBAL=
        git rev-parse --short=7 HEAD
        RESULT_VARIABLE git_result
        OUTPUT_VARIABLE short_id
        OUTPUT_STRIP_TRAILING_WHITESPACE
        ERROR_QUIET)
    if(NOT git_result STREQUAL "0" OR short_id STREQUAL "")
        message(FATAL_ERROR "Could not determine firmware Git short commit ID")
    endif()
    set(version "v0.0.0-${short_id}")
endif()

string(REPLACE "\"" "\\\"" version "${version}")
file(CONFIGURE OUTPUT "${VERSION_HEADER}"
    CONTENT "#pragma once\n#define ETHERGALLOP_FIRMWARE_VERSION \"@version@\"\n" @ONLY)
