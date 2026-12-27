# Tests of flags.cmake (cmake -P; the stxlib_windows_libcxx_flags test):
#   F1  libc++'s clang-cl standard option becomes the GNU spelling of the
#       fixed standard, and nothing else changes;
#   F2  a fixed GNU standard, and clang-cl's own spelling under the MSVC
#       frontend, are no finding;
#   F3  every "latest" standard is a finding, in either frontend and
#       spelling, inside a generator expression or a flag string too;
#   F4  an MSVC-style /std: under the GNU frontend is a finding.
include("${CMAKE_CURRENT_LIST_DIR}/flags.cmake")
set(failures 0)

function(expect label actual wanted)
    if(NOT "${actual}" STREQUAL "${wanted}")
        message(SEND_ERROR "FAILED ${label}: '${actual}', wanted '${wanted}'")
    endif()
endfunction()

function(expect_findings label count frontend)
    stx_libcxx_flag_findings(found "${frontend}" "${label}" ${ARGN})
    list(LENGTH found actual)
    if(NOT actual EQUAL count)
        message(SEND_ERROR "FAILED ${label}: ${actual} findings, wanted ${count}: ${found}")
    endif()
endfunction()

stx_libcxx_gnu_standard(rewritten -nostdinc++ /std:c++latest -fno-exceptions)
expect("F1 rewrite" "${rewritten}" "-nostdinc++;-std=c++26;-fno-exceptions")
stx_libcxx_gnu_standard(rewritten -std=c++20 /W4)
expect("F1 others kept" "${rewritten}" "-std=c++20;/W4")

expect_findings("F2 GNU fixed" 0 GNU -std=c++26 -nostdinc++ "-isystem C:/std/include")
expect_findings("F2 clang-cl fixed" 0 MSVC /std:c++20)

expect_findings("F3 clang-cl latest" 1 MSVC /std:c++latest)
expect_findings("F3 GNU latest" 1 GNU -std=c++latest)
expect_findings("F3 gnu++latest" 1 GNU -std=gnu++latest)
expect_findings("F3 generator expression" 1 GNU "$<$<COMPILE_LANGUAGE:CXX>:-std=c++latest>")
expect_findings("F3 flag string" 1 GNU "-O2 -std=c++latest -DNDEBUG")

expect_findings("F4 GNU /std:" 1 GNU /std:c++20)
expect_findings("F4 GNU -std:" 1 GNU -std:c++20)
expect_findings("F4 generator expression" 1 GNU "$<$<COMPILE_LANGUAGE:CXX>:/std:c++20>")
message(STATUS "tools/windows_libcxx/test_flags.cmake: done")
