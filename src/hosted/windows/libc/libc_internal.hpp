// STXlib's C library for {x86_64,aarch64}-pc-windows-msvc: the pieces its
// translation units share. Not a public header: only libc/*.cpp include it.
//
// The library imports kernel32 only (the ntdll and bcryptprimitives entries
// it uses are found at run time by name); its declarations are
// crt/include's, so every definition here matches a declaration there.
// README.md beside this file says what is per image and what is the
// process's.

#pragma once

#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <wchar.h>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

namespace stxlib::windows_libc {

// ---- errors ------------------------------------------------------------------

// Stores value in the calling thread's errno.
void set_errno(int value) noexcept;
// The errno value Microsoft's C runtime gives a Win32 error code (Learn,
// "errno, _doserrno, _sys_errlist, and _sys_nerr": _doserrno keeps the
// system code, errno the mapped value).
[[nodiscard]] int errno_from_win32(DWORD error) noexcept;
// Stores error in _doserrno and its mapped value in errno.
void set_errno_from_win32(DWORD error) noexcept;
// set_errno_from_win32(GetLastError()).
void set_errno_from_last_error() noexcept;

// strerror's text for an errno value ("Unknown error" for one without its own).
[[nodiscard]] const char* message_for(int value) noexcept;

// A parameter Microsoft's C runtime hands to its invalid parameter handler
// (a null pointer to a _s function, a buffer too small for its result):
// the process ends by __fastfail(FAST_FAIL_INVALID_ARG), as the default
// handler of a release program does.
[[noreturn]] void invalid_parameter() noexcept;

// ---- locks ---------------------------------------------------------------------

// A slim lock for the library's tables; constinit-constructible.
class Lock final {
public:
    constexpr Lock() noexcept = default;
    Lock(const Lock&) = delete;
    Lock& operator=(const Lock&) = delete;
    void acquire() noexcept;
    void release() noexcept;
    [[nodiscard]] bool try_acquire() noexcept;

private:
    SRWLOCK lock_ = SRWLOCK_INIT;
};

// Holds a Lock for a scope.
class Hold final {
public:
    explicit Hold(Lock& lock) noexcept : lock_(lock) { lock_.acquire(); }
    Hold(const Hold&) = delete;
    Hold& operator=(const Hold&) = delete;
    ~Hold() { lock_.release(); }

private:
    Lock& lock_;
};

// Holds a Lock for a scope: waits for it when wait is true, else takes it
// only if it is free. held() says whether it was taken.
class MaybeHold final {
public:
    MaybeHold(Lock& lock, const bool wait) noexcept : lock_(lock), held_(true) {
        if (wait) {
            lock_.acquire();
        } else {
            held_ = lock_.try_acquire();
        }
    }
    MaybeHold(const MaybeHold&) = delete;
    MaybeHold& operator=(const MaybeHold&) = delete;
    ~MaybeHold() {
        if (held_) lock_.release();
    }
    [[nodiscard]] bool held() const noexcept { return held_; }

private:
    Lock& lock_;
    bool held_;
};

// A lock the owning thread may take again (a stream's: _lock_file and then
// fprintf on the same thread). A release by a thread that does not hold it
// is an invalid parameter (the process ends).
class RecursiveLock final {
public:
    constexpr RecursiveLock() noexcept = default;
    RecursiveLock(const RecursiveLock&) = delete;
    RecursiveLock& operator=(const RecursiveLock&) = delete;
    void acquire() noexcept;
    void release() noexcept;
    [[nodiscard]] bool try_acquire() noexcept;

private:
    SRWLOCK lock_ = SRWLOCK_INIT;
    DWORD owner_ = 0;
    unsigned depth_ = 0;
};

// ---- text ----------------------------------------------------------------------

// The replacement character an encoding error becomes where output must go on.
inline constexpr char32_t replacement_character = 0xFFFD;

// Decodes one UTF-8 sequence at text (available bytes): the code point and
// the bytes it took, or 0 bytes for an incomplete sequence and -1 for an
// invalid one (overlong, surrogate, above U+10FFFF, bad continuation).
struct Decoded final {
    char32_t point;
    int length;
};
[[nodiscard]] Decoded decode_utf8(const unsigned char* text, size_t available) noexcept;
// Writes point as UTF-8 to out (room for 4 bytes); returns the byte count.
int encode_utf8(char32_t point, char* out) noexcept;
// UTF-16 units point needs (1 or 2) and the units themselves.
int encode_utf16(char32_t point, wchar_t* out) noexcept;

// The C library's own memory, for everything it allocates itself: what it
// keeps past the call (the descriptor table, streams and their buffers, the
// exit tables, the getenv cache) and what it frees before it returns, but
// not what it hands to the caller (hand_out). Always the process heap's (heap/heap.hpp, allocate): only the public malloc family
// (memory.cpp) takes a ManagedThread's arena, which goes at the run's kill.
// As malloc, calloc, realloc and free otherwise: null with ENOMEM; a block
// of either kind is released by free or own_release; a pointer that is no
// block ends the process.
[[nodiscard]] void* own_allocate(size_t size) noexcept;
[[nodiscard]] void* own_zeroed(size_t count, size_t size) noexcept;
[[nodiscard]] void* own_resize(void* block, size_t size) noexcept;
void own_release(void* block) noexcept;

// A copy of `text` for the caller to free. What a C function hands to the
// program (_strdup, _wcsdup, _dupenv_s, _wdupenv_s, and _getcwd, _wgetcwd,
// _fullpath and _wfullpath without a buffer) is the program's, as malloc's
// blocks are: the public malloc's, so on a ManagedThread it is the run's
// arena's and goes at the run's kill, and nothing of the library's keeps
// it. At least `at_least` units (0: the text and its terminator). Null for
// a null text, and null with ENOMEM.
[[nodiscard]] char* hand_out(const char* text, size_t at_least) noexcept;
[[nodiscard]] wchar_t* hand_out(const wchar_t* text, size_t at_least) noexcept;

// A narrow (UTF-8) string as a new UTF-16 string from malloc, or null with
// errno set (EILSEQ for invalid UTF-8, ENOMEM).
[[nodiscard]] wchar_t* widen(const char* text) noexcept;
// A UTF-16 string as a new UTF-8 string from malloc, or null with errno set
// (EILSEQ for an unpaired surrogate, ENOMEM).
[[nodiscard]] char* narrow(const wchar_t* text) noexcept;

// A narrow argument converted for a wide Win32 call, released at scope end.
class WideText final {
public:
    explicit WideText(const char* text) noexcept;
    WideText(const WideText&) = delete;
    WideText& operator=(const WideText&) = delete;
    ~WideText();
    // Null when the conversion failed or text was null (errno is set:
    // EILSEQ, ENOMEM or EINVAL).
    [[nodiscard]] const wchar_t* get() const noexcept { return text_; }

private:
    wchar_t* text_ = nullptr;
};

// ---- descriptors ------------------------------------------------------------------

// An open descriptor's handle with the descriptor's entry held for the
// hold's life, so a close on another thread waits until the call that uses
// the handle is done (read_descriptor and write_descriptor hold it the same
// way). The handle is INVALID_HANDLE_VALUE, with errno EBADF, when the
// descriptor is not open. Hold one descriptor at a time, except the spawn's
// standard three, taken in order.
class HandleHold final {
public:
    explicit HandleHold(int descriptor) noexcept;
    HandleHold(const HandleHold&) = delete;
    HandleHold& operator=(const HandleHold&) = delete;
    ~HandleHold();
    [[nodiscard]] HANDLE handle() const noexcept { return handle_; }

private:
    Lock* lock_ = nullptr;
    HANDLE handle_ = INVALID_HANDLE_VALUE;
};
// Writes bytes through a descriptor: a console gets them as UTF-16 (a
// sequence split across calls is completed on the next one). Returns the
// bytes taken, or -1 with errno set.
int write_descriptor(int descriptor, const void* bytes, size_t count) noexcept;
// Reads up to count bytes; a console's UTF-16 input arrives as UTF-8 with
// CR LF as LF. Returns the bytes read (0 at end of file), or -1 with errno.
int read_descriptor(int descriptor, void* bytes, size_t count) noexcept;
// Opens path (UTF-16) with _open's flags and sharing; returns the new
// descriptor or -1 with errno set.
int open_descriptor(const wchar_t* path, int flags, int share, int permission) noexcept;

// ---- streams ------------------------------------------------------------------------

// The formatter's access to a stream (stdio.cpp): the stream's lock, and
// byte writes, reads and push-back while it is held. write_stream_unlocked
// returns false (the stream's error flag set) when the bytes did not all go;
// getc_stream_unlocked returns EOF at the end or on an error.
void lock_stream(FILE* stream) noexcept;
void unlock_stream(FILE* stream) noexcept;
[[nodiscard]] bool write_stream_unlocked(FILE* stream, const char* bytes, size_t count) noexcept;
[[nodiscard]] int getc_stream_unlocked(FILE* stream) noexcept;
void ungetc_stream_unlocked(FILE* stream, int character) noexcept;
[[nodiscard]] bool stream_failed_unlocked(FILE* stream) noexcept;

// Holds a stream's lock for a scope (lock_stream, unlock_stream).
class StreamHold final {
public:
    explicit StreamHold(FILE& stream) noexcept : stream_(stream) { lock_stream(&stream_); }
    StreamHold(const StreamHold&) = delete;
    StreamHold& operator=(const StreamHold&) = delete;
    ~StreamHold() { unlock_stream(&stream_); }

private:
    FILE& stream_;
};

// Flushes every open stream of this image. At process end (ending true) a
// stream whose lock another thread holds is skipped rather than waited for:
// that thread may have been ended inside the call.
void flush_all_streams(bool ending) noexcept;

// ---- process ------------------------------------------------------------------------

// The program's exit sequence (exit, and main's return through it): the
// main thread's thread_local destructors, the atexit table, the streams,
// then ExitProcess.
[[noreturn]] void exit_program(int status) noexcept;

// ---- time ---------------------------------------------------------------------------

// Seconds since 1970-01-01 UTC from a FILETIME (100 ns since 1601), and back.
[[nodiscard]] int64_t seconds_from_filetime(const FILETIME& time) noexcept;
[[nodiscard]] FILETIME filetime_from_seconds(int64_t seconds) noexcept;

// ---- environment ------------------------------------------------------------------

// A variable's value as a new UTF-16 string from malloc, or null when it is
// not set (errno untouched) or memory ran out (errno ENOMEM). It asks again
// with a larger buffer while the variable grows between the calls.
[[nodiscard]] wchar_t* read_variable(const wchar_t* name) noexcept;

// The process environment as a new UTF-16 block (name=value\0 ... \0\0) from
// malloc, built from an array of narrow or wide "name=value" strings for
// CreateProcessW; null with errno set on failure. A null array gives null
// with no error (the child inherits the process's environment).
[[nodiscard]] wchar_t* environment_block_from(const char* const* entries) noexcept;
[[nodiscard]] wchar_t* environment_block_from(const wchar_t* const* entries) noexcept;

}  // namespace stxlib::windows_libc
