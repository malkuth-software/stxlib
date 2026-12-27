# The language standard libc++'s own sources compile with, spelled for the
# driver that compiles them. Included by toolchain.cmake beside this file, and
# by test_flags.cmake (cmake -P, the stxlib_windows_libcxx_flags test).
#
# libc++ 23.1.7 asks for C++26 for its own sources (libcxx/CMakeLists.txt,
# cxx_add_basic_build_flags). It spells that /std:c++latest when it believes
# the compiler is clang-cl, which it decides from CMAKE_CXX_SIMULATE_ID MSVC
# alone. clang++ with an -msvc target simulates MSVC too, but its command
# line is GNU's (CMAKE_CXX_COMPILER_FRONTEND_VARIANT GNU): it reads
# /std:c++latest as a file name, and the standard it would name is whatever
# clang calls latest. At the end of the configuration toolchain.cmake turns
# that option into the GNU spelling of the fixed standard below, then refuses
# the configuration if any compile option or flag variable still has an
# MSVC-style /std: under the GNU driver, or names a "latest" standard.
#
# When the pinned LLVM release changes, set the standard to what the new
# libcxx/CMakeLists.txt asks for.
include_guard(GLOBAL)

set(STX_LIBCXX_STANDARD 26)

# stx_libcxx_gnu_standard(<out> <options>...): the options with libc++'s
# clang-cl spelling of its standard replaced by the GNU spelling.
function(stx_libcxx_gnu_standard out)
    set(result)
    foreach(option IN LISTS ARGN)
        if(option STREQUAL "/std:c++latest")
            set(option "-std=c++${STX_LIBCXX_STANDARD}")
        endif()
        list(APPEND result "${option}")
    endforeach()
    set(${out} "${result}" PARENT_SCOPE)
endfunction()

# stx_libcxx_flag_findings(<out> <frontend> <where> <strings>...): one line
# for each string (an option, or a flag variable's whole value) that names a
# "latest" standard, or, under the GNU frontend, has an MSVC-style /std:.
function(stx_libcxx_flag_findings out frontend where)
    set(found)
    foreach(text IN LISTS ARGN)
        string(TOLOWER "${text}" lower)
        if(lower MATCHES "std[:=][a-z+]*latest")
            list(APPEND found "${where}: '${text}' names no fixed standard")
        elseif(frontend STREQUAL "GNU" AND lower MATCHES "[/-]std:")
            list(APPEND found "${where}: '${text}' is clang-cl's spelling, under the GNU driver")
        endif()
    endforeach()
    set(${out} "${found}" PARENT_SCOPE)
endfunction()

# Every directory of the configuration, from the top.
function(_stx_libcxx_directories out)
    set(pending "${CMAKE_SOURCE_DIR}")
    set(all)
    while(pending)
        list(POP_FRONT pending directory)
        list(APPEND all "${directory}")
        get_property(below DIRECTORY "${directory}" PROPERTY SUBDIRECTORIES)
        list(APPEND pending ${below})
    endwhile()
    set(${out} "${all}" PARENT_SCOPE)
endfunction()

# Run at the end of the top directory (toolchain.cmake defers it there):
# rewrite every target's standard option, then check every option and flag.
function(stx_libcxx_flags_at_end)
    set(frontend "${CMAKE_CXX_COMPILER_FRONTEND_VARIANT}")
    set(findings)
    _stx_libcxx_directories(directories)
    foreach(directory IN LISTS directories)
        get_property(options DIRECTORY "${directory}" PROPERTY COMPILE_OPTIONS)
        stx_libcxx_flag_findings(found "${frontend}" "directory ${directory}" ${options})
        list(APPEND findings ${found})
        get_property(targets DIRECTORY "${directory}" PROPERTY BUILDSYSTEM_TARGETS)
        foreach(target IN LISTS targets)
            foreach(property IN ITEMS COMPILE_OPTIONS INTERFACE_COMPILE_OPTIONS COMPILE_FLAGS)
                get_target_property(options ${target} ${property})
                if(NOT options)
                    continue()
                endif()
                if(frontend STREQUAL "GNU" AND NOT property STREQUAL "COMPILE_FLAGS")
                    stx_libcxx_gnu_standard(rewritten ${options})
                    if(NOT rewritten STREQUAL options)
                        set_property(TARGET ${target} PROPERTY ${property} "${rewritten}")
                        set(options "${rewritten}")
                    endif()
                endif()
                stx_libcxx_flag_findings(found "${frontend}" "${target} ${property}" ${options})
                list(APPEND findings ${found})
            endforeach()
        endforeach()
    endforeach()
    string(TOUPPER "${CMAKE_BUILD_TYPE}" type)
    foreach(variable IN ITEMS CMAKE_C_FLAGS CMAKE_CXX_FLAGS CMAKE_C_FLAGS_${type} CMAKE_CXX_FLAGS_${type})
        stx_libcxx_flag_findings(found "${frontend}" "${variable}" "${${variable}}")
        list(APPEND findings ${found})
    endforeach()
    if(findings)
        list(JOIN findings "\n  " text)
        message(FATAL_ERROR "tools/windows_libcxx: the standard is not spelled for the driver:\n  ${text}")
    endif()
    message(STATUS "tools/windows_libcxx: libc++ compiles as C++${STX_LIBCXX_STANDARD}, spelled for the ${frontend} driver")
endfunction()
