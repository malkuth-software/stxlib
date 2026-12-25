# stxlib_managed_profile(<target>): compiles a content target under the
# ManagedThread safe-point profile (tools/managed_safepoints/README.md;
# GUI.Forms docs/user/managed-threads.md). The sources see
# STXLIB_MANAGED_PROFILE=1, which marks the units STXC's managed-profile
# pass verifies, and the compiler runs the profile's passes in one of two
# forms:
#
# - built in: a compiler with the pass linked in as LLVM's static
#   extension (the harness's own LLVM packages, toolchain-cache's recipe;
#   the only form on Windows) gets -mllvm -managed-safepoints-enable;
# - the plugin: any other clang loads STXLIB_MANAGED_SAFEPOINTS_PLUGIN with
#   -fpass-plugin. STXlib's own build sets it when STXLIB_MANAGED_SAFEPOINTS
#   is on; an installed STXlib (or stx) finds it at lib/stxlib.
#
# The built-in form is probed once (STXLIB_MANAGED_SAFEPOINTS_BUILT_IN) and
# wins: loading the plugin into a compiler that has the pass built in would
# register its options twice. Without either the call says so and changes
# nothing: content then runs as uninstrumented code, which the runtime meets
# only with the bounded abandon.
#
# STXLIB_MANAGED_PROFILE_LTO_BACKEND (built-in form only): under LTO,
# instrument in the LTO backend, after cross-unit inlining, instead of at
# the end of each unit's pre-link pipeline (pass.cpp, "Which functions, and
# when"). The linker's LTO backend must be our toolchain's, and it runs the
# pass only when given -managed-safepoints-enable, so the target's link gets
# it too, in the form of the linker CMake reports: /mllvm: for lld-link,
# -mllvm for ld.lld and ld64.
include_guard(GLOBAL)
include(CheckCXXSourceCompiles)

option(STXLIB_MANAGED_PROFILE_LTO_BACKEND
       "Under LTO, instrument ManagedThread content in the LTO backend (needs the pass built into the toolchain)" OFF)

if(NOT DEFINED STXLIB_MANAGED_SAFEPOINTS_BUILT_IN AND CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    set(stxlib_managed_saved_flags "${CMAKE_REQUIRED_FLAGS}")
    set(stxlib_managed_saved_quiet "${CMAKE_REQUIRED_QUIET}")
    set(CMAKE_REQUIRED_FLAGS "${CMAKE_REQUIRED_FLAGS} -mllvm -managed-safepoints-enable")
    set(CMAKE_REQUIRED_QUIET ON)
    # An unknown -mllvm option is an error, so this compiles only where the
    # pass is built in.
    check_cxx_source_compiles("int main() { return 0; }" STXLIB_MANAGED_SAFEPOINTS_BUILT_IN)
    set(CMAKE_REQUIRED_FLAGS "${stxlib_managed_saved_flags}")
    set(CMAKE_REQUIRED_QUIET "${stxlib_managed_saved_quiet}")
endif()

if(NOT STXLIB_MANAGED_SAFEPOINTS_PLUGIN)
    foreach(stxlib_managed_candidate
            "${CMAKE_CURRENT_LIST_DIR}/../../stxlib/stxlib_managed_safepoints${CMAKE_SHARED_MODULE_SUFFIX}"
            "${CMAKE_CURRENT_LIST_DIR}/../../stxlib/stxlib_managed_safepoints.so")
        if(EXISTS "${stxlib_managed_candidate}")
            get_filename_component(stxlib_managed_found "${stxlib_managed_candidate}" REALPATH)
            set(STXLIB_MANAGED_SAFEPOINTS_PLUGIN "${stxlib_managed_found}" CACHE INTERNAL
                "The managed safe-point pass plugin")
            break()
        endif()
    endforeach()
endif()

# The link option that turns the pass on in the linker's LTO backend, chosen
# by the linker CMake found (CMAKE_CXX_COMPILER_LINKER_ID and the linker's
# name; CMake 3.29 or later reports them).
function(_stxlib_managed_backend_link_option out)
    set(stxlib_managed_linker_id "${CMAKE_CXX_COMPILER_LINKER_ID}")
    get_filename_component(stxlib_managed_linker_name "${CMAKE_CXX_COMPILER_LINKER}" NAME_WE)
    if(stxlib_managed_linker_name STREQUAL "lld-link"
       OR (stxlib_managed_linker_id STREQUAL "LLD" AND CMAKE_CXX_COMPILER_LINKER_FRONTEND_VARIANT STREQUAL "MSVC"))
        set(${out} "LINKER:/mllvm:-managed-safepoints-enable" PARENT_SCOPE)
    elseif(stxlib_managed_linker_id STREQUAL "LLD" OR stxlib_managed_linker_id STREQUAL "AppleClang")
        set(${out} "LINKER:-mllvm,-managed-safepoints-enable" PARENT_SCOPE)
    else()
        message(FATAL_ERROR "STXLIB_MANAGED_PROFILE_LTO_BACKEND: the LTO backend must be our toolchain's (lld or "
                            "lld-link) or ld64, and CMake reports the linker as '${stxlib_managed_linker_id}' "
                            "(${CMAKE_CXX_COMPILER_LINKER}); without the switch the backend would leave the "
                            "content uninstrumented. Link with lld, or turn the option off.")
    endif()
endfunction()

function(stxlib_managed_profile target)
    if(NOT TARGET ${target})
        message(FATAL_ERROR "stxlib_managed_profile: no target ${target}")
    endif()
    if(STXLIB_MANAGED_SAFEPOINTS_BUILT_IN)
        target_compile_options(${target} PRIVATE "SHELL:-mllvm -managed-safepoints-enable")
        if(STXLIB_MANAGED_PROFILE_LTO_BACKEND)
            target_compile_options(${target} PRIVATE "SHELL:-mllvm -managed-safepoints-lto=backend")
            # PUBLIC: a library's objects reach the LTO backend at its
            # consumer's link.
            _stxlib_managed_backend_link_option(stxlib_managed_link_option)
            target_link_options(${target} PUBLIC "${stxlib_managed_link_option}")
        endif()
        target_compile_definitions(${target} PRIVATE STXLIB_MANAGED_PROFILE=1)
        return()
    endif()
    if(NOT STXLIB_MANAGED_SAFEPOINTS_PLUGIN)
        message(STATUS "stxlib_managed_profile(${target}): the compiler has no built-in safe-point pass and there "
                       "is no plugin (STXLIB_MANAGED_SAFEPOINTS is off or unavailable here); ${target} builds "
                       "uninstrumented")
        return()
    endif()
    if(NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang" OR CMAKE_CXX_SIMULATE_ID STREQUAL "MSVC")
        message(WARNING "stxlib_managed_profile(${target}): the plugin loads only into clang (not clang-cl), and "
                        "this compiler has no built-in pass; ${target} builds uninstrumented")
        return()
    endif()
    if(STXLIB_MANAGED_PROFILE_LTO_BACKEND)
        message(WARNING "stxlib_managed_profile(${target}): STXLIB_MANAGED_PROFILE_LTO_BACKEND needs the pass built "
                        "into the toolchain; with the plugin the profile instruments before the link")
    endif()
    target_compile_options(${target} PRIVATE "-fpass-plugin=${STXLIB_MANAGED_SAFEPOINTS_PLUGIN}")
    target_compile_definitions(${target} PRIVATE STXLIB_MANAGED_PROFILE=1)
    # A cache that hashes the command line but not the plugin's contents
    # would keep objects from an older plugin; the object depends on it.
    get_target_property(stxlib_managed_sources ${target} SOURCES)
    if(stxlib_managed_sources)
        set_property(SOURCE ${stxlib_managed_sources} TARGET_DIRECTORY ${target} APPEND PROPERTY
                     OBJECT_DEPENDS "${STXLIB_MANAGED_SAFEPOINTS_PLUGIN}")
    endif()
    if(TARGET stxlib_managed_safepoints)
        add_dependencies(${target} stxlib_managed_safepoints)
    endif()
endfunction()
