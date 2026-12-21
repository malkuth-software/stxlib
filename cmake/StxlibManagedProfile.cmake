# stxlib_managed_profile(<target>): compiles a content target under the
# ManagedThread safe-point profile (tools/managed_safepoints/README.md;
# GUI.Forms docs/user/managed-threads.md): clang loads the pass plugin
# (-fpass-plugin) and the sources see STXLIB_MANAGED_PROFILE=1, which marks
# the units STXC's managed-profile pass verifies.
#
# The plugin is STXLIB_MANAGED_SAFEPOINTS_PLUGIN: STXlib's own build sets it
# when STXLIB_MANAGED_SAFEPOINTS is on; an installed STXlib finds it beside
# this file (lib/stxlib). Without a plugin the call says so and changes
# nothing: content then runs as uninstrumented code, which the runtime
# meets only with the bounded abandon.
include_guard(GLOBAL)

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

function(stxlib_managed_profile target)
    if(NOT TARGET ${target})
        message(FATAL_ERROR "stxlib_managed_profile: no target ${target}")
    endif()
    if(NOT STXLIB_MANAGED_SAFEPOINTS_PLUGIN)
        message(STATUS "stxlib_managed_profile(${target}): no safe-point plugin (STXLIB_MANAGED_SAFEPOINTS is off "
                       "or unavailable here); ${target} builds uninstrumented")
        return()
    endif()
    if(NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang" OR CMAKE_CXX_SIMULATE_ID STREQUAL "MSVC")
        message(WARNING "stxlib_managed_profile(${target}): the plugin loads only into clang (not clang-cl); "
                        "${target} builds uninstrumented")
        return()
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
