# Read after CMake's Windows platform rules (CMAKE_USER_MAKE_RULES_OVERRIDE,
# set by cmake/windows-msvc-own.cmake):
# a program is linked without an import library.
#
# STXlib's C library exports stxlib_libc_program_exit from every image,
# programs included, so that a DLL's exit can reach the program's
# (src/hosted/windows/libc/startup.cpp). CMake's executable link rule
# (Platform/Windows-Clang.cmake) passes /implib:<TARGET_IMPLIB> to every
# program, so lld-link wrote <program>.lib beside each one. On RAVEN, the
# font pack tool's import library overwrote the static stx_fontpack.lib
# of the same base name. A program's import library is never linked
# against: no program in the family sets ENABLE_EXPORTS. So the rule drops
# the option, and no program is given an import library to write. The export
# stays in the image, where GetProcAddress finds it.
#
# CMAKE_<LANG>_LINK_EXECUTABLE is not a cache entry. CMake sets it on every
# configure from the platform module, then reads this file, so the edit
# holds for a fresh cache and an existing one alike.
foreach(_stxwin_lang IN ITEMS C CXX)
    if(DEFINED CMAKE_${_stxwin_lang}_LINK_EXECUTABLE)
        # The GNU-style clang driver passes it through -Xlinker; clang-cl
        # and link.exe-style rules spell it bare.
        string(REPLACE " -Xlinker /implib:<TARGET_IMPLIB>" "" _stxwin_rule "${CMAKE_${_stxwin_lang}_LINK_EXECUTABLE}")
        string(REPLACE " /implib:<TARGET_IMPLIB>" "" _stxwin_rule "${_stxwin_rule}")
        # Dropping /implib names no file, but lld-link still writes
        # <program>.lib for any image that exports a symbol, and every
        # program exports stxlib_libc_program_exit. /noimplib stops it. It
        # goes in front of <LINK_FLAGS>, so a target that wants an import
        # library could still ask for one after it.
        if(_stxwin_rule MATCHES "-Xlinker ")
            string(REPLACE "<LINK_FLAGS>" "-Xlinker /noimplib <LINK_FLAGS>" _stxwin_rule "${_stxwin_rule}")
        else()
            string(REPLACE "<LINK_FLAGS>" "/noimplib <LINK_FLAGS>" _stxwin_rule "${_stxwin_rule}")
        endif()
        set(CMAKE_${_stxwin_lang}_LINK_EXECUTABLE "${_stxwin_rule}")
    endif()
endforeach()
unset(_stxwin_rule)
unset(_stxwin_lang)
