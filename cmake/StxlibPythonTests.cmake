# stxlib_python_test(NAME <name> WEIGHT HEAVY|LIGHT COMMAND <arguments>...):
# registers a test that runs <arguments> under the Python interpreter
# (Python3_EXECUTABLE, -I and the rest are the caller's). Every Python test
# STXlib registers goes through here and says its weight, and
# stxlib_python_test_weights (tools/check_test_weights.py) fails the run when
# one does not.
#
# HEAVY: the test reads the source tree (the root, src, include or runtime,
# whole), or spends more than 2 s alone on the M4 (about 8 s on a hosted
# Windows runner). Heavy tests share one RESOURCE_LOCK, so ctest never runs
# two at once: under ctest --parallel on a loaded runner, four of them side by
# side took a 17 s test past its 60 s budget (STXlib CI, 2026-12-26). Their
# COST is high, so ctest starts them first and their chain overlaps the
# compiled tests instead of following them. A heavy test that alone comes
# near half its budget on a hosted Windows runner is split, not locked.
#
# LIGHT: everything else, which stays parallel.
include_guard(GLOBAL)

set(STXLIB_PYTHON_HEAVY_LOCK stxlib_python_heavy)

function(stxlib_python_test)
    cmake_parse_arguments(PARSE_ARGV 0 arg "" "NAME;WEIGHT" "COMMAND")
    if(NOT arg_NAME OR NOT arg_COMMAND OR arg_UNPARSED_ARGUMENTS)
        message(FATAL_ERROR "stxlib_python_test(NAME <name> WEIGHT HEAVY|LIGHT COMMAND <arguments>...)")
    endif()
    if(NOT arg_WEIGHT STREQUAL "HEAVY" AND NOT arg_WEIGHT STREQUAL "LIGHT")
        message(FATAL_ERROR "stxlib_python_test(${arg_NAME}): WEIGHT is HEAVY or LIGHT, not '${arg_WEIGHT}'")
    endif()
    add_test(NAME ${arg_NAME} COMMAND ${Python3_EXECUTABLE} ${arg_COMMAND})
    if(arg_WEIGHT STREQUAL "HEAVY")
        set_tests_properties(${arg_NAME} PROPERTIES LABELS stxlib_python_heavy
            RESOURCE_LOCK ${STXLIB_PYTHON_HEAVY_LOCK} COST 1000)
    else()
        set_tests_properties(${arg_NAME} PROPERTIES LABELS stxlib_python_light)
    endif()
endfunction()
