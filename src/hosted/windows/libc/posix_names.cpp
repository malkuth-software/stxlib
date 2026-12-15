// The POSIX names Microsoft's headers declare beside the underscore names
// (Learn: "Compatibility", the POSIX function names), each forwarding to its
// underscore form; crt/include/stxlib_crt_common.h declares them
// _STXLIB_LIBC_POSIX. The variadic process forms (execl, spawnl and the
// like) are in process.cpp, where the argument lists are collected.

#include "libc_internal.hpp"

#include <conio.h>
#include <direct.h>
#include <fcntl.h>
#include <io.h>
#include <process.h>
#include <stdarg.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/timeb.h>
#include <sys/utime.h>
#include <time.h>

static_assert(sizeof(struct stat) == sizeof(struct _stat64i32));
static_assert(sizeof(struct timeb) == sizeof(struct __timeb64));
static_assert(sizeof(struct utimbuf) == sizeof(struct __utimbuf64));

extern "C" {

int __cdecl getch(void) {
    return _getch();
}

int __cdecl getche(void) {
    return _getche();
}

int __cdecl kbhit(void) {
    return _kbhit();
}

int __cdecl putch(const int character) {
    return _putch(character);
}

int __cdecl ungetch(const int character) {
    return _ungetch(character);
}

int __cdecl cputs(const char* const text) {
    return _cputs(text);
}

char* __cdecl getcwd(char* const buffer, const int size) {
    return _getcwd(buffer, size);
}

int __cdecl chdir(const char* const path) {
    return _chdir(path);
}

int __cdecl mkdir(const char* const path) {
    return _mkdir(path);
}

int __cdecl rmdir(const char* const path) {
    return _rmdir(path);
}

int __cdecl access(const char* const path, const int mode) {
    return _access(path, mode);
}

int __cdecl chmod(const char* const path, const int permission) {
    return _chmod(path, permission);
}

int __cdecl chsize(const int descriptor, const long size) {
    return _chsize(descriptor, size);
}

int __cdecl close(const int descriptor) {
    return _close(descriptor);
}

int __cdecl creat(const char* const path, const int permission) {
    return _creat(path, permission);
}

int __cdecl dup(const int descriptor) {
    return _dup(descriptor);
}

int __cdecl dup2(const int descriptor, const int target) {
    return _dup2(descriptor, target);
}

int __cdecl eof(const int descriptor) {
    return _eof(descriptor);
}

long __cdecl filelength(const int descriptor) {
    return _filelength(descriptor);
}

int __cdecl isatty(const int descriptor) {
    return _isatty(descriptor);
}

int __cdecl locking(const int descriptor, const int mode, const long count) {
    return _locking(descriptor, mode, count);
}

long __cdecl lseek(const int descriptor, const long offset, const int origin) {
    return _lseek(descriptor, offset, origin);
}

char* __cdecl mktemp(char* const name_template) {
    return _mktemp(name_template);
}

int __cdecl read(const int descriptor, void* const buffer, const unsigned count) {
    return _read(descriptor, buffer, count);
}

int __cdecl setmode(const int descriptor, const int mode) {
    return _setmode(descriptor, mode);
}

long __cdecl tell(const int descriptor) {
    return _tell(descriptor);
}

int __cdecl umask(const int mask) {
    return _umask(mask);
}

int __cdecl unlink(const char* const path) {
    return _unlink(path);
}

int __cdecl write(const int descriptor, const void* const buffer, const unsigned count) {
    return _write(descriptor, buffer, count);
}

intptr_t __cdecl cwait(int* const status, const intptr_t process, const int action) {
    return _cwait(status, process, action);
}

int __cdecl getpid(void) {
    return _getpid();
}

intptr_t __cdecl execv(const char* const path, const char* const* const arguments) {
    return _execv(path, arguments);
}

intptr_t __cdecl execve(const char* const path, const char* const* const arguments, const char* const* const environment) {
    return _execve(path, arguments, environment);
}

intptr_t __cdecl execvp(const char* const path, const char* const* const arguments) {
    return _execvp(path, arguments);
}

intptr_t __cdecl execvpe(const char* const path, const char* const* const arguments, const char* const* const environment) {
    return _execvpe(path, arguments, environment);
}

intptr_t __cdecl spawnv(const int mode, const char* const path, const char* const* const arguments) {
    return _spawnv(mode, path, arguments);
}

intptr_t __cdecl spawnve(const int mode, const char* const path, const char* const* const arguments, const char* const* const environment) {
    return _spawnve(mode, path, arguments, environment);
}

intptr_t __cdecl spawnvp(const int mode, const char* const path, const char* const* const arguments) {
    return _spawnvp(mode, path, arguments);
}

intptr_t __cdecl spawnvpe(const int mode, const char* const path, const char* const* const arguments, const char* const* const environment) {
    return _spawnvpe(mode, path, arguments, environment);
}

int __cdecl fcloseall(void) {
    return _fcloseall();
}

FILE* __cdecl fdopen(const int descriptor, const char* const mode) {
    return _fdopen(descriptor, mode);
}

int __cdecl fgetchar(void) {
    return _fgetchar();
}

int __cdecl fileno(FILE* const stream) {
    return _fileno(stream);
}

int __cdecl flushall(void) {
    return _flushall();
}

int __cdecl fputchar(const int character) {
    return _fputchar(character);
}

char* __cdecl itoa(const int value, char* const buffer, const int radix) {
    return _itoa(value, buffer, radix);
}

char* __cdecl ltoa(const long value, char* const buffer, const int radix) {
    return _ltoa(value, buffer, radix);
}

char* __cdecl ultoa(const unsigned long value, char* const buffer, const int radix) {
    return _ultoa(value, buffer, radix);
}

int __cdecl putenv(const char* const assignment) {
    return _putenv(assignment);
}

void* __cdecl memccpy(void* const destination, const void* const source, const int character, const size_t count) {
    return _memccpy(destination, source, character, count);
}

int __cdecl memicmp(const void* const left, const void* const right, const size_t count) {
    return _memicmp(left, right, count);
}

int __cdecl strcmpi(const char* const left, const char* const right) {
    return _stricmp(left, right);
}

int __cdecl stricmp(const char* const left, const char* const right) {
    return _stricmp(left, right);
}

int __cdecl strnicmp(const char* const left, const char* const right, const size_t count) {
    return _strnicmp(left, right, count);
}

char* __cdecl strdup(const char* const text) {
    return _strdup(text);
}

char* __cdecl strlwr(char* const text) {
    return _strlwr(text);
}

char* __cdecl strupr(char* const text) {
    return _strupr(text);
}

void __cdecl tzset(void) {
    _tzset();
}

wchar_t* __cdecl wcsdup(const wchar_t* const text) {
    return _wcsdup(text);
}

int __cdecl wcsicmp(const wchar_t* const left, const wchar_t* const right) {
    return _wcsicmp(left, right);
}

int __cdecl wcsnicmp(const wchar_t* const left, const wchar_t* const right, const size_t count) {
    return _wcsnicmp(left, right, count);
}

wchar_t* __cdecl wcslwr(wchar_t* const text) {
    return _wcslwr(text);
}

wchar_t* __cdecl wcsupr(wchar_t* const text) {
    return _wcsupr(text);
}

// The permission argument is read only with _O_CREAT, as _open reads it:
// without that flag a caller passes none.
int __cdecl open(const char* const path, const int flags, ...) {
    int permission = _S_IREAD | _S_IWRITE;
    if ((flags & _O_CREAT) != 0) {
        va_list list;
        va_start(list, flags);
        permission = va_arg(list, int);
        va_end(list);
    }
    return _open(path, flags, permission);
}

int __cdecl sopen(const char* const path, const int flags, const int share, ...) {
    int permission = _S_IREAD | _S_IWRITE;
    if ((flags & _O_CREAT) != 0) {
        va_list list;
        va_start(list, share);
        permission = va_arg(list, int);
        va_end(list);
    }
    return _sopen(path, flags, share, permission);
}

int __cdecl stat(const char* const path, struct stat* const status) {
    return _stat64i32(path, reinterpret_cast<struct _stat64i32*>(status));
}

int __cdecl fstat(const int descriptor, struct stat* const status) {
    return _fstat64i32(descriptor, reinterpret_cast<struct _stat64i32*>(status));
}

void __cdecl ftime(struct timeb* const now) {
    _ftime64(reinterpret_cast<struct __timeb64*>(now));
}

int __cdecl utime(const char* const path, struct utimbuf* const times) {
    return _utime64(path, reinterpret_cast<struct __utimbuf64*>(times));
}

}  // extern "C"
