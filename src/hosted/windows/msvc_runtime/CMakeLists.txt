# STXlib's MSVC C++ runtime (README.md beside this file): the targets only,
# no project of its own. Added by the root build when STXLIB_MSVC_RUNTIME is
# ON (x86_64-pc-windows-msvc and aarch64-pc-windows-msvc), and by the conformance suite's "ours"
# side (tests/msvc_runtime), so both build the same libraries the same way.
#
# Targets:
#   stxlib_msvc_runtime_static  the runtime proper, linked into one image
#   stxlib_msvc_runtime         the shared form, stxlib_msvc_runtime.dll
#   stxlib_msvc_runtime_module  per image, whichever form it uses: memcpy and
#                               the string group, operator new and delete,
#                               the type_info vtable
#
# The startup shim (src/hosted/windows_msvc_startup, target
# stx_msvc_startup) owns everything else an image needs: the entry points,
# __chkstk, _fltused, thread-safe statics, TLS and the exit tables (the
# per-symbol owners, projects queue claude__windows-msvc-target.md). The
# shared runtime links it for its DLL entry; the shared form is defined only when that
# target exists when this directory is added.
#
# Headers: the sources include only STXlib's own C library and Windows API
# headers and libc++ (system_interim.h); the toolchain gives -nostdinc and
# those include folders.

if(NOT WIN32 OR MINGW OR NOT CMAKE_CXX_SIMULATE_ID STREQUAL "MSVC")
    message(FATAL_ERROR "the MSVC runtime is built for x86_64-pc-windows-msvc or aarch64-pc-windows-msvc with clang only")
endif()
# STXLIB_WINDOWS_ARCH and the assembly suffix (thunks_<arch>.S, setjmp_<arch>.S).
include("${CMAKE_CURRENT_LIST_DIR}/../windows_arch.cmake")

set(stxlib_msvc_runtime_dir "${CMAKE_CURRENT_SOURCE_DIR}")
get_filename_component(stxlib_msvc_runtime_include "${CMAKE_CURRENT_SOURCE_DIR}/../../../../include" ABSOLUTE)

# The runtime proper, kept free of exceptions and RTTI. The parts of the
# exception handling differ by target (windows_arch.cmake): STXlib's own
# runtime for the stx vendor, the funclet runtime for pc. The second goes
# when the pinned compiler has the stx target (README.md, "To delete").
get_filename_component(stxlib_exceptions_dir "${CMAKE_CURRENT_SOURCE_DIR}/../../exceptions" ABSOLUTE)
get_filename_component(stxlib_msvc_runtime_sources "${CMAKE_CURRENT_SOURCE_DIR}/../../.." ABSOLUTE)
set(stxlib_msvc_runtime_core_sources
    "${stxlib_msvc_runtime_dir}/terminate.cpp"
    "${stxlib_msvc_runtime_dir}/rtti.cpp"
    "${stxlib_msvc_runtime_dir}/structured_handler.cpp"
    "${stxlib_msvc_runtime_dir}/jump.cpp"
    "${stxlib_msvc_runtime_dir}/setjmp_${STXLIB_WINDOWS_ASM_SUFFIX}.S")
if(STXLIB_WINDOWS_ARCH STREQUAL "arm64")
    list(APPEND stxlib_msvc_runtime_core_sources "${stxlib_msvc_runtime_dir}/funclet_arm64.S")
endif()
set(stxlib_msvc_runtime_hooks_sources "${stxlib_msvc_runtime_dir}/cxx_hooks.cpp")
if(STXLIB_WINDOWS_STX_EXCEPTIONS)
    list(APPEND stxlib_msvc_runtime_core_sources
        "${stxlib_exceptions_dir}/catch_table.cpp"
        "${stxlib_exceptions_dir}/core.cpp"
        "${stxlib_exceptions_dir}/entries_${STXLIB_WINDOWS_ASM_SUFFIX}.S"
        "${stxlib_exceptions_dir}/frames_windows.cpp"
        "${stxlib_exceptions_dir}/host_windows.cpp"
        "${stxlib_exceptions_dir}/step_windows_${STXLIB_WINDOWS_ASM_SUFFIX}.cpp"
        "${stxlib_exceptions_dir}/symbols_microsoft.cpp"
        "${stxlib_exceptions_dir}/types_microsoft.cpp")
    list(APPEND stxlib_msvc_runtime_hooks_sources
        "${stxlib_exceptions_dir}/copied_microsoft.cpp"
        "${stxlib_exceptions_dir}/guarded.cpp")
    set(stxlib_msvc_runtime_exports "${stxlib_msvc_runtime_dir}/stxlib_msvc_runtime_stx.def")
else()
    list(APPEND stxlib_msvc_runtime_core_sources
        "${stxlib_msvc_runtime_dir}/runtime_state.cpp"
        "${stxlib_msvc_runtime_dir}/throw.cpp"
        "${stxlib_msvc_runtime_dir}/frame_handler.cpp"
        "${stxlib_msvc_runtime_dir}/exception_ptr.cpp"
        "${stxlib_msvc_runtime_dir}/thunks_${STXLIB_WINDOWS_ASM_SUFFIX}.S")
    set(stxlib_msvc_runtime_exports "${stxlib_msvc_runtime_dir}/stxlib_msvc_runtime.def")
endif()
message(STATUS "MSVC runtime: exceptions for ${STXLIB_WINDOWS_TRIPLE}")
add_library(stxlib_msvc_runtime_core OBJECT ${stxlib_msvc_runtime_core_sources})
target_include_directories(stxlib_msvc_runtime_core PRIVATE "${stxlib_msvc_runtime_include}" "${stxlib_msvc_runtime_sources}")
target_compile_options(stxlib_msvc_runtime_core PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-fno-exceptions -fno-rtti>)
if(STXLIB_WINDOWS_STX_EXCEPTIONS)
    # An exception walks out through these too; whichever toolchain file is used.
    target_compile_options(stxlib_msvc_runtime_core PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-fasynchronous-unwind-tables>)
endif()

# The hooks that construct and throw libc++'s std::bad_alloc, bad_cast and
# bad_typeid, and the guarded calls and copies of the exception runtime:
# with new_delete.cpp below, the files built with exceptions.
add_library(stxlib_msvc_runtime_hooks OBJECT ${stxlib_msvc_runtime_hooks_sources})
target_include_directories(stxlib_msvc_runtime_hooks PRIVATE "${stxlib_msvc_runtime_include}" "${stxlib_msvc_runtime_sources}")
target_compile_options(stxlib_msvc_runtime_hooks PRIVATE -fexceptions -fcxx-exceptions)

add_library(stxlib_msvc_runtime_static STATIC
    $<TARGET_OBJECTS:stxlib_msvc_runtime_core>
    $<TARGET_OBJECTS:stxlib_msvc_runtime_hooks>)

# new_delete.cpp once per replaceable function (STXLIB_NEW_DELETE_PART), so
# each is its own archive member and a program's partial replacement links.
set(stxlib_new_delete_parts)
foreach(part RANGE 19)
    set(part_source "${CMAKE_CURRENT_BINARY_DIR}/new_delete_part_${part}.cpp")
    set(part_text "#define STXLIB_NEW_DELETE_PART ${part}\n#include \"${stxlib_msvc_runtime_dir}/new_delete.cpp\"\n")
    if(EXISTS "${part_source}")
        file(READ "${part_source}" part_old)
    else()
        set(part_old "")
    endif()
    if(NOT part_old STREQUAL part_text)
        file(WRITE "${part_source}" "${part_text}")
    endif()
    list(APPEND stxlib_new_delete_parts "${part_source}")
endforeach()
add_library(stxlib_msvc_runtime_module STATIC
    "${stxlib_msvc_runtime_dir}/module_static.cpp"
    "${stxlib_msvc_runtime_dir}/strings.cpp"
    ${stxlib_new_delete_parts})
target_include_directories(stxlib_msvc_runtime_module PRIVATE "${stxlib_msvc_runtime_include}"
    "${stxlib_msvc_runtime_dir}")
# Source properties are scoped to this directory, where the targets that
# compile these files are defined.
set_source_files_properties("${stxlib_msvc_runtime_dir}/strings.cpp" PROPERTIES COMPILE_OPTIONS "-ffreestanding;-fno-builtin")
set_source_files_properties(${stxlib_new_delete_parts} PROPERTIES COMPILE_OPTIONS "-fexceptions;-fcxx-exceptions")

# The shared form takes its entry point, _DllMainCRTStartup, and its exit
# table from the startup; the runtime itself needs no initialisation
# (runtime_state.cpp: constant initialisation, TLS slots on first use).
if(TARGET stx_msvc_startup)
add_library(stxlib_msvc_runtime SHARED
    $<TARGET_OBJECTS:stxlib_msvc_runtime_core>
    $<TARGET_OBJECTS:stxlib_msvc_runtime_hooks>
    "${stxlib_msvc_runtime_exports}")
target_link_libraries(stxlib_msvc_runtime PRIVATE stx_msvc_startup stxlib_msvc_runtime_module)
target_link_options(stxlib_msvc_runtime PRIVATE "LINKER:/ENTRY:_DllMainCRTStartup")
else()
    message(STATUS "MSVC runtime: no stx_msvc_startup target yet, so no shared form (add the startup first)")
endif()
