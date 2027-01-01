# Read after CMake's Darwin platform rules (CMAKE_USER_MAKE_RULES_OVERRIDE of
# cmake/macos-from-linux.cmake): archives in the Darwin format, which
# llvm-ar writes only when asked on a Linux or Windows host, and llvm-ranlib
# without cctools' -no_warning_for_no_symbols and -c, which it does not take.
# The runtime path flag: CMake's Darwin rules name it only when the host's
# sw_vers reports macOS 10.5 or later, which no Linux host does. Without it a
# shared library's install name is bare (libname.1.dylib, not
# @rpath/libname.1.dylib) and nothing that links it gets an LC_RPATH, so the
# Mac cannot load it.
foreach(_stxmac_lang C CXX OBJC OBJCXX)
    set(CMAKE_SHARED_LIBRARY_RUNTIME_${_stxmac_lang}_FLAG "-Wl,-rpath,")
endforeach()
foreach(_stxmac_lang C CXX OBJC OBJCXX ASM)
    set(CMAKE_${_stxmac_lang}_ARCHIVE_CREATE "<CMAKE_AR> --format=darwin qc <TARGET> <LINK_FLAGS> <OBJECTS>")
    set(CMAKE_${_stxmac_lang}_ARCHIVE_APPEND "<CMAKE_AR> --format=darwin q <TARGET> <LINK_FLAGS> <OBJECTS>")
    set(CMAKE_${_stxmac_lang}_ARCHIVE_FINISH "<CMAKE_RANLIB> <TARGET>")
endforeach()
