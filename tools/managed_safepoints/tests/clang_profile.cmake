# Compiles e2e_content.cpp with the plugin and checks the IR (cmake -P):
#   -DCOMPILER=<clang++> -DPLUGIN=<plugin> -DSOURCE=<e2e_content.cpp> -DOUTPUT=<file.ll>
execute_process(
    COMMAND "${COMPILER}" -std=c++20 -O2 -fno-exceptions -fno-discard-value-names -S -emit-llvm "-fpass-plugin=${PLUGIN}"
            "${SOURCE}" -o "${OUTPUT}"
    RESULT_VARIABLE status
    ERROR_VARIABLE errors)
if(NOT status EQUAL 0)
    message(FATAL_ERROR "clang with the plugin failed (${status}):\n${errors}")
endif()
file(READ "${OUTPUT}" ir)
foreach(wanted
        "\"stxlib-managed\"=\"1\""
        "\"stxlib-managed-boundary\""
        "call void @stxlib_managed_poll_slow()"
        "@llvm.threadlocal.address.p0(ptr align 16 @stxlib_managed_poll_words)"
        "stxlib.depth.in"
        "stxlib.depth.out")
    string(FIND "${ir}" "${wanted}" at)
    if(at EQUAL -1)
        message(FATAL_ERROR "the instrumented IR lacks ${wanted}; see ${OUTPUT}")
    endif()
endforeach()
