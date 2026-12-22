# Runs one mode of the exception conformance program (conformance.cpp).
#   PROGRAM   the program
#   MODE      all, or a mode of modes.txt
#   EXPECTED  the file the output of `all` must equal
#   AFTER     for the other modes, stdout after "before the throw"
#   REPORT    for the other modes, a pattern stderr must match
execute_process(COMMAND "${PROGRAM}" "${MODE}" RESULT_VARIABLE result OUTPUT_VARIABLE output ERROR_VARIABLE errors)
string(REPLACE "\r\n" "\n" output "${output}")
if(MODE STREQUAL "all")
    file(READ "${EXPECTED}" expected)
    if(NOT result EQUAL 0)
        message(FATAL_ERROR "all ended with ${result}\n${output}${errors}")
    endif()
else()
    set(expected "before the throw\n")
    if(NOT AFTER STREQUAL "")
        string(APPEND expected "${AFTER}\n")
    endif()
    if(result EQUAL 0)
        message(FATAL_ERROR "${MODE} ended without a failure\n${output}${errors}")
    endif()
    if(NOT errors MATCHES "${REPORT}")
        message(FATAL_ERROR "${MODE}: the report does not match ${REPORT}\n${errors}")
    endif()
endif()
if(NOT output STREQUAL expected)
    message(FATAL_ERROR "${MODE}: expected\n${expected}got\n${output}${errors}")
endif()
