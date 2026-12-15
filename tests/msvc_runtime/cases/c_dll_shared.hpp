#pragma once

// Shared by c_dll.cpp (the program) and c_dll_library.cpp (its DLL).

#include <stddef.h>

#ifdef C_DLL_LIBRARY
#define C_DLL_API extern "C" __declspec(dllexport)
#else
#define C_DLL_API extern "C" __declspec(dllimport)
#endif

C_DLL_API void* library_allocate(size_t size);
C_DLL_API void library_release(void* block);
C_DLL_API int library_check(const void* block, size_t size);
C_DLL_API void library_register_exit();
C_DLL_API void library_say(const char* text);
