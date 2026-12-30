execute_process(
    COMMAND "${TEST_EXECUTABLE}" -functions
    RESULT_VARIABLE list_result
    OUTPUT_VARIABLE functions
    ERROR_VARIABLE list_error)
if(NOT "${list_result}" STREQUAL "0" OR functions STREQUAL "")
    message(FATAL_ERROR "Could not list QML tests: ${list_error}")
endif()

string(REPLACE "\r\n" "\n" functions "${functions}")
string(REPLACE "\n" ";" functions "${functions}")
foreach(function IN LISTS functions)
    if(function STREQUAL "")
        continue()
    endif()
    string(REGEX REPLACE "\\(\\)$" "" function "${function}")
    execute_process(
        COMMAND "${TEST_EXECUTABLE}" "${function}" -silent
        RESULT_VARIABLE result
        OUTPUT_VARIABLE output
        ERROR_VARIABLE error)
    if(NOT "${result}" STREQUAL "0")
        message(FATAL_ERROR "QML test ${function} failed:\n${output}\n${error}")
    endif()
endforeach()
