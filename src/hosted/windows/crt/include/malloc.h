/* malloc.h for {x86_64,aarch64}-pc-windows-msvc: the Microsoft
 * allocation functions (Learn, "_aligned_malloc", "_aligned_free",
 * "_aligned_realloc", "_msize", "_callnewh", "_alloca").
 *
 * Ownership: release a block from _aligned_malloc with _aligned_free and a
 * block from malloc with free (Learn). This library's two families share
 * one block format, so each release takes the other's blocks too
 * (libc/memory.cpp); callers must not rely on that.
 */
#ifndef STXLIB_CRT_MALLOC_H
#define STXLIB_CRT_MALLOC_H

#include "stxlib_crt_common.h"

_STXLIB_CRT_BEGIN

_STXLIB_LIBC void* __cdecl malloc(size_t size);
_STXLIB_LIBC void* __cdecl calloc(size_t count, size_t size);
_STXLIB_LIBC void* __cdecl realloc(void* block, size_t size);
_STXLIB_LIBC void __cdecl free(void* block);
_STXLIB_LIBC size_t __cdecl _msize(void* block);

_STXLIB_LIBC void* __cdecl _aligned_malloc(size_t size, size_t alignment);
_STXLIB_LIBC void* __cdecl _aligned_realloc(void* block, size_t size, size_t alignment);
_STXLIB_LIBC void __cdecl _aligned_free(void* block);
_STXLIB_LIBC size_t __cdecl _aligned_msize(void* block, size_t alignment, size_t offset);

/* Calls the installed new handler for a failed allocation of size bytes;
 * nonzero when a handler ran and the allocation should be retried. */
_STXLIB_LIBC int __cdecl _callnewh(size_t size);

_STXLIB_CRT_END

/* Stack allocation: the compiler's builtin (no library call; clang emits the
 * __chkstk probe for large frames). */
#define _alloca(size) __builtin_alloca(size)
#define alloca(size) __builtin_alloca(size)

#endif /* STXLIB_CRT_MALLOC_H */
