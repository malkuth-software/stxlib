# The ManagedThread profile's safe-point pass plugin (README.md). A
# development program of its own, built against the LLVM of the compiler
# that will load it (the harness's 23.1.7): STXlib's CMakeLists.txt builds
# it as an external project when STXLIB_MANAGED_SAFEPOINTS is on, with
# LLVM_DIR beside that compiler. Never linked into any product.
#
#   stxlib_managed_safepoints   the plugin clang loads (-fpass-plugin=); it
#                               links no LLVM library: the compiler that
#                               loads it provides LLVM's symbols
#   managed_safepoints_check    the IR test driver (check.cpp), linked with
#                               LLVM's own libraries
cmake_minimum_required(VERSION 3.25)
project(stxlib_managed_safepoints LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

find_package(LLVM REQUIRED CONFIG)
if(NOT LLVM_VERSION_MAJOR STREQUAL "23")
    message(FATAL_ERROR "the managed safe-point plugin is written for LLVM 23; LLVM_DIR found ${LLVM_PACKAGE_VERSION}")
endif()
if(NOT LLVM_PACKAGE_VERSION VERSION_EQUAL "23.1.7")
    message(WARNING "the managed safe-point plugin is pinned to LLVM 23.1.7 (the harness's); building against "
                    "${LLVM_PACKAGE_VERSION}: load it only into a clang of that release")
endif()

set(stxlib_managed_output "${CMAKE_CURRENT_BINARY_DIR}")

add_library(stxlib_managed_safepoints_pass OBJECT pass.cpp)
target_include_directories(stxlib_managed_safepoints_pass SYSTEM PUBLIC ${LLVM_INCLUDE_DIRS})
target_compile_definitions(stxlib_managed_safepoints_pass PUBLIC ${LLVM_DEFINITIONS})
set_target_properties(stxlib_managed_safepoints_pass PROPERTIES POSITION_INDEPENDENT_CODE ON)
if(NOT LLVM_ENABLE_RTTI)
    target_compile_options(stxlib_managed_safepoints_pass PUBLIC -fno-rtti)
endif()
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
    target_compile_options(stxlib_managed_safepoints_pass PRIVATE -Wall -Wextra -Wpedantic)
endif()

# Linking the object library brings its objects and its LLVM usage requirements.
add_library(stxlib_managed_safepoints MODULE plugin.cpp)
target_link_libraries(stxlib_managed_safepoints PRIVATE stxlib_managed_safepoints_pass)
set_target_properties(stxlib_managed_safepoints PROPERTIES
    PREFIX ""
    LIBRARY_OUTPUT_DIRECTORY "${stxlib_managed_output}"
    LIBRARY_OUTPUT_DIRECTORY_RELEASE "${stxlib_managed_output}"
    LIBRARY_OUTPUT_DIRECTORY_DEBUG "${stxlib_managed_output}")
if(APPLE)
    # LLVM's symbols come from the clang that loads the plugin.
    target_link_options(stxlib_managed_safepoints PRIVATE "LINKER:-undefined,dynamic_lookup")
endif()

# The test driver links the pass directly, with LLVM's libraries: the
# shared libLLVM where the package is built around it, the components
# otherwise (the harness's Linux archive keeps the static libraries).
add_executable(managed_safepoints_check check.cpp)
target_link_libraries(managed_safepoints_check PRIVATE stxlib_managed_safepoints_pass)
if(LLVM_LINK_LLVM_DYLIB AND TARGET LLVM)
    target_link_libraries(managed_safepoints_check PRIVATE LLVM)
else()
    llvm_map_components_to_libnames(stxlib_managed_llvm_libraries
        core irreader passes analysis transformutils support targetparser)
    target_link_libraries(managed_safepoints_check PRIVATE ${stxlib_managed_llvm_libraries})
endif()
set_target_properties(managed_safepoints_check PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${stxlib_managed_output}"
    RUNTIME_OUTPUT_DIRECTORY_RELEASE "${stxlib_managed_output}"
    RUNTIME_OUTPUT_DIRECTORY_DEBUG "${stxlib_managed_output}")
