# A one-thread web program's memory (STXLIB_EMSCRIPTEN_THREADS OFF): sized
# when the program is linked, never grown. Every such program links it the
# same way, STXlib's own tests included, so a test runs in the memory a
# program has, and the two cannot drift (2026-12-27: with no setting of
# their own, 451 of the 659 threads-off tests ran in Emscripten's default
# 16 MiB and aborted at their first growth, in abortOnCannotGrowMemory).
#
# stxlib_web_fixed_memory_options(<out-var>
#     LINEAR_BYTES <bytes> STACK_BYTES <bytes> EXHAUSTION <abort|refuse>
#     [FIXED_REGION_BYTES <bytes>])
#   Sets <out-var> to the link options:
#   - INITIAL_MEMORY = MAXIMUM_MEMORY = LINEAR_BYTES (a multiple of 64 KiB)
#     and ALLOW_MEMORY_GROWTH=0: the module's linear memory, all of it from
#     the start. It holds the image, the stack, Emscripten's malloc (the C
#     code and the page's own copies) and, without a fixed region, STXlib's
#     regions, which minmallocpp_os_emscripten.cpp takes from the break.
#   - STACK_SIZE = STACK_BYTES: the page thread's stack. Emscripten's default
#     is 64 KiB, with no guard below it (the threads-on settings explain the
#     4 MiB STXlib gives every thread, CMakeLists.txt).
#   - EXHAUSTION: what an allocation past the memory does. refuse
#     (ABORTING_MALLOC=0): malloc and the break answer null, and STXlib's
#     allocator reports out_of_memory, as with threads on; abort
#     (ABORTING_MALLOC=1): the program ends with Emscripten's diagnostic
#     (GUI.Forms' static web build).
#   - FIXED_REGION_BYTES, with STXLIB_MINMALLOCPP_FIXED_REGION=static: the
#     block's size (STXLIB_MINMALLOCPP_FIXED_BYTES). It lies in the image and
#     spans its size rounded up to whole 16 MiB regions (wasm32's) plus one
#     region of alignment slack (minmallocpp_os_fixed.cpp); the memory must
#     leave at least 8 MiB beside that span and the stack.
#
# stxlib_web_fixed_memory(<target> <PRIVATE|PUBLIC|INTERFACE> <options...>)
#   Adds those options to <target>'s link.
#
# Installed beside the package's config (stx cmake/Stxlib.cmake), so a
# consumer calls it after find_package(stxlib).
include_guard(GLOBAL)

function(stxlib_web_fixed_memory_options out)
    cmake_parse_arguments(PARSE_ARGV 1 memory "" "LINEAR_BYTES;STACK_BYTES;EXHAUSTION;FIXED_REGION_BYTES" "")
    if(memory_UNPARSED_ARGUMENTS)
        message(FATAL_ERROR "stxlib_web_fixed_memory: unknown arguments ${memory_UNPARSED_ARGUMENTS}")
    endif()
    foreach(size IN ITEMS LINEAR_BYTES STACK_BYTES)
        if(NOT memory_${size} MATCHES "^[1-9][0-9]*$")
            message(FATAL_ERROR "stxlib_web_fixed_memory: ${size} must be a decimal byte count, not '${memory_${size}}'")
        endif()
    endforeach()
    math(EXPR page "${memory_LINEAR_BYTES} % 65536")
    if(NOT page EQUAL 0)
        message(FATAL_ERROR "stxlib_web_fixed_memory: LINEAR_BYTES (${memory_LINEAR_BYTES}) must be a multiple of 65536")
    endif()
    if(memory_EXHAUSTION STREQUAL "refuse")
        set(aborting 0)
    elseif(memory_EXHAUSTION STREQUAL "abort")
        set(aborting 1)
    else()
        message(FATAL_ERROR "stxlib_web_fixed_memory: EXHAUSTION is abort or refuse, not '${memory_EXHAUSTION}'")
    endif()
    set(span 0)
    if(DEFINED memory_FIXED_REGION_BYTES)
        if(NOT memory_FIXED_REGION_BYTES MATCHES "^[1-9][0-9]*$")
            message(FATAL_ERROR "stxlib_web_fixed_memory: FIXED_REGION_BYTES must be a decimal byte count")
        endif()
        math(EXPR span "((${memory_FIXED_REGION_BYTES} + 16777215) / 16777216 + 1) * 16777216")
    endif()
    math(EXPR room "${memory_LINEAR_BYTES} - ${span} - ${memory_STACK_BYTES}")
    if(room LESS 8388608)
        message(FATAL_ERROR "stxlib_web_fixed_memory: LINEAR_BYTES (${memory_LINEAR_BYTES}) leaves less than 8 MiB "
                            "beside the stack (${memory_STACK_BYTES}) and the fixed region's span (${span})")
    endif()
    # One word each, in this order: the form and order GUI.Forms' static
    # web host linked before it called this, so its programs' link lines
    # did not change.
    set(${out}
        -sALLOW_MEMORY_GROWTH=0
        -sABORTING_MALLOC=${aborting}
        -sINITIAL_MEMORY=${memory_LINEAR_BYTES}
        -sMAXIMUM_MEMORY=${memory_LINEAR_BYTES}
        -sSTACK_SIZE=${memory_STACK_BYTES}
        PARENT_SCOPE)
endfunction()

function(stxlib_web_fixed_memory target scope)
    if(NOT TARGET ${target})
        message(FATAL_ERROR "stxlib_web_fixed_memory: no target ${target}")
    endif()
    if(NOT scope MATCHES "^(PRIVATE|PUBLIC|INTERFACE)$")
        message(FATAL_ERROR "stxlib_web_fixed_memory: the scope is PRIVATE, PUBLIC or INTERFACE, not '${scope}'")
    endif()
    stxlib_web_fixed_memory_options(options ${ARGN})
    target_link_options(${target} ${scope} ${options})
endfunction()
