// errno, _doserrno, the Win32 error mapping, the message table and the
// library's locks.
//
// errno and _doserrno are per thread (C17 7.5; Learn, "errno, _doserrno,
// _sys_errlist, and _sys_nerr") and per image: each image's library keeps
// its own, as Microsoft's static C runtime does. They are thread_local with
// constant initializers, so the loader's implicit TLS serves every thread,
// including threads the library did not start (Windows Vista and later give
// a dynamically loaded image's TLS to existing threads too).
//
// The mapping from Win32 codes is the table Microsoft's runtime documents
// by behaviour: each code below is the one its functions report for the
// matching failure; any other code maps to EINVAL. The messages are the
// texts Microsoft's strerror returns for 0-42 (Learn's table of errno
// constants names each condition) and the POSIX supplement's names for
// 100-140; _sys_nerr is 43 (crt/REFERENCES.md).

#include "libc_internal.hpp"

#include <string.h>

namespace stxlib::windows_libc {

namespace {

constinit thread_local int thread_errno = 0;
constinit thread_local unsigned long thread_doserrno = 0;

struct Mapping final {
    DWORD error;
    int value;
};

constexpr Mapping win32_mappings[] = {
    {ERROR_INVALID_FUNCTION, EINVAL},
    {ERROR_FILE_NOT_FOUND, ENOENT},
    {ERROR_PATH_NOT_FOUND, ENOENT},
    {ERROR_TOO_MANY_OPEN_FILES, EMFILE},
    {ERROR_ACCESS_DENIED, EACCES},
    {ERROR_INVALID_HANDLE, EBADF},
    {ERROR_ARENA_TRASHED, ENOMEM},
    {ERROR_NOT_ENOUGH_MEMORY, ENOMEM},
    {ERROR_INVALID_BLOCK, ENOMEM},
    {ERROR_BAD_ENVIRONMENT, E2BIG},
    {ERROR_BAD_FORMAT, ENOEXEC},
    {ERROR_INVALID_ACCESS, EINVAL},
    {ERROR_INVALID_DATA, EINVAL},
    {ERROR_OUTOFMEMORY, ENOMEM},
    {ERROR_INVALID_DRIVE, ENOENT},
    {ERROR_CURRENT_DIRECTORY, EACCES},
    {ERROR_NOT_SAME_DEVICE, EXDEV},
    {ERROR_NO_MORE_FILES, ENOENT},
    {ERROR_WRITE_PROTECT, EACCES},
    {ERROR_SHARING_VIOLATION, EACCES},
    {ERROR_LOCK_VIOLATION, EACCES},
    {ERROR_HANDLE_EOF, EINVAL},
    {ERROR_BAD_NETPATH, ENOENT},
    {ERROR_NETWORK_ACCESS_DENIED, EACCES},
    {ERROR_BAD_NET_NAME, ENOENT},
    {ERROR_FILE_EXISTS, EEXIST},
    {ERROR_CANNOT_MAKE, EACCES},
    {ERROR_FAIL_I24, EACCES},
    {ERROR_INVALID_PARAMETER, EINVAL},
    {ERROR_NO_PROC_SLOTS, EAGAIN},
    {ERROR_DRIVE_LOCKED, EACCES},
    {ERROR_BROKEN_PIPE, EPIPE},
    {ERROR_DISK_FULL, ENOSPC},
    {ERROR_INVALID_TARGET_HANDLE, EBADF},
    {ERROR_WAIT_NO_CHILDREN, ECHILD},
    {ERROR_CHILD_NOT_COMPLETE, ECHILD},
    {ERROR_DIRECT_ACCESS_HANDLE, EBADF},
    {ERROR_NEGATIVE_SEEK, EINVAL},
    {ERROR_SEEK_ON_DEVICE, EACCES},
    {ERROR_DIR_NOT_EMPTY, ENOTEMPTY},
    {ERROR_NOT_LOCKED, EACCES},
    {ERROR_BAD_PATHNAME, ENOENT},
    {ERROR_MAX_THRDS_REACHED, EAGAIN},
    {ERROR_LOCK_FAILED, EACCES},
    {ERROR_ALREADY_EXISTS, EEXIST},
    {ERROR_FILENAME_EXCED_RANGE, ENOENT},
    {ERROR_NESTING_NOT_ALLOWED, EAGAIN},
    {ERROR_NO_UNICODE_TRANSLATION, EILSEQ},
    {ERROR_NOT_ENOUGH_QUOTA, ENOMEM},
};

// Microsoft's message for each value 0-42; 43 ("Unknown error") is the
// text of every value without its own.
constexpr const char* classic_messages[] = {
    "No error",
    "Operation not permitted",
    "No such file or directory",
    "No such process",
    "Interrupted function call",
    "Input/output error",
    "No such device or address",
    "Arg list too long",
    "Exec format error",
    "Bad file descriptor",
    "No child processes",
    "Resource temporarily unavailable",
    "Not enough space",
    "Permission denied",
    "Bad address",
    "Unknown error",
    "Resource device",
    "File exists",
    "Improper link",
    "No such device",
    "Not a directory",
    "Is a directory",
    "Invalid argument",
    "Too many open files in system",
    "Too many open files",
    "Inappropriate I/O control operation",
    "Unknown error",
    "File too large",
    "No space left on device",
    "Invalid seek",
    "Read-only file system",
    "Too many links",
    "Broken pipe",
    "Domain error",
    "Result too large",
    "Unknown error",
    "Resource deadlock avoided",
    "Unknown error",
    "Filename too long",
    "No locks available",
    "Function not implemented",
    "Directory not empty",
    "Illegal byte sequence",
    "Unknown error",
};
constexpr int classic_count = 43;
static_assert(sizeof(classic_messages) / sizeof(classic_messages[0]) == classic_count + 1,
              "a message for each value 0-42 and the unknown text");

// The POSIX supplement (errno.h, 100-140), by value.
constexpr const char* supplement_messages[] = {
    "address in use",
    "address not available",
    "address family not supported",
    "connection already in progress",
    "bad message",
    "operation canceled",
    "connection aborted",
    "connection refused",
    "connection reset",
    "destination address required",
    "host unreachable",
    "identifier removed",
    "operation in progress",
    "already connected",
    "too many symbolic link levels",
    "message size",
    "network down",
    "network reset",
    "network unreachable",
    "no buffer space",
    "no message available",
    "no link",
    "no message",
    "no protocol option",
    "no stream resources",
    "not a stream",
    "not connected",
    "state not recoverable",
    "not a socket",
    "not supported",
    "operation not supported",
    "unknown error",
    "value too large",
    "owner dead",
    "protocol error",
    "protocol not supported",
    "wrong protocol type",
    "stream timeout",
    "timed out",
    "text file busy",
    "operation would block",
};
constexpr int supplement_first = 100;
constexpr int supplement_count = static_cast<int>(sizeof(supplement_messages) / sizeof(supplement_messages[0]));

// _sys_errlist's storage: the classic texts as char* (the documented type).
constinit char* errlist_storage[classic_count] = {};
constinit INIT_ONCE errlist_once = INIT_ONCE_STATIC_INIT;
constinit int sys_nerr_value = classic_count;

BOOL CALLBACK fill_errlist(INIT_ONCE* const once, void* const parameter, void** const context) {
    static_cast<void>(once);
    static_cast<void>(parameter);
    static_cast<void>(context);
    for (int index = 0; index < classic_count; ++index) {
        errlist_storage[index] = const_cast<char*>(classic_messages[index]);
    }
    return TRUE;
}

}  // namespace

const char* message_for(const int value) noexcept {
    const char* message = classic_messages[classic_count];
    if (value >= 0 && value < classic_count) {
        message = classic_messages[value];
    } else if (value >= supplement_first && value < supplement_first + supplement_count) {
        message = supplement_messages[value - supplement_first];
    }
    return message;
}

void set_errno(const int value) noexcept {
    thread_errno = value;
}

int errno_from_win32(const DWORD error) noexcept {
    int value = EINVAL;
    for (const Mapping& mapping : win32_mappings) {
        if (mapping.error == error) {
            value = mapping.value;
            break;
        }
    }
    if (error >= ERROR_WRITE_PROTECT && error <= ERROR_SHARING_BUFFER_EXCEEDED) value = EACCES;
    if (error >= ERROR_INVALID_STARTING_CODESEG && error <= ERROR_INFLOOP_IN_RELOC_CHAIN) value = ENOEXEC;
    return value;
}

void set_errno_from_win32(const DWORD error) noexcept {
    thread_doserrno = error;
    thread_errno = errno_from_win32(error);
}

void set_errno_from_last_error() noexcept {
    set_errno_from_win32(GetLastError());
}

void invalid_parameter() noexcept {
    __fastfail(FAST_FAIL_INVALID_ARG);
}

void Lock::acquire() noexcept {
    AcquireSRWLockExclusive(&lock_);
}

void Lock::release() noexcept {
    ReleaseSRWLockExclusive(&lock_);
}

bool Lock::try_acquire() noexcept {
    const bool taken = TryAcquireSRWLockExclusive(&lock_) != FALSE;
    return taken;
}

// owner_ is written only by the holder of lock_ and read by other threads
// only to compare with their own id, which it can never equal while they
// do not hold the lock; the atomic builtins keep those reads whole.
void RecursiveLock::acquire() noexcept {
    const DWORD self = GetCurrentThreadId();
    if (__atomic_load_n(&owner_, __ATOMIC_RELAXED) == self) {
        depth_ = depth_ + 1;
        return;
    }
    AcquireSRWLockExclusive(&lock_);
    __atomic_store_n(&owner_, self, __ATOMIC_RELAXED);
    depth_ = 1;
}

void RecursiveLock::release() noexcept {
    if (__atomic_load_n(&owner_, __ATOMIC_RELAXED) != GetCurrentThreadId() || depth_ == 0) invalid_parameter();
    depth_ = depth_ - 1;
    if (depth_ == 0) {
        __atomic_store_n(&owner_, static_cast<DWORD>(0), __ATOMIC_RELAXED);
        ReleaseSRWLockExclusive(&lock_);
    }
}

bool RecursiveLock::try_acquire() noexcept {
    const DWORD self = GetCurrentThreadId();
    if (__atomic_load_n(&owner_, __ATOMIC_RELAXED) == self) {
        depth_ = depth_ + 1;
        return true;
    }
    if (TryAcquireSRWLockExclusive(&lock_) == FALSE) return false;
    __atomic_store_n(&owner_, self, __ATOMIC_RELAXED);
    depth_ = 1;
    return true;
}

}  // namespace stxlib::windows_libc

using stxlib::windows_libc::invalid_parameter;
using stxlib::windows_libc::message_for;
using stxlib::windows_libc::thread_doserrno;
using stxlib::windows_libc::thread_errno;

extern "C" {

int* __cdecl _errno(void) {
    return &thread_errno;
}

errno_t __cdecl _set_errno(const int value) {
    thread_errno = value;
    return 0;
}

errno_t __cdecl _get_errno(int* const value) {
    if (value == nullptr) invalid_parameter();
    *value = thread_errno;
    return 0;
}

unsigned long* __cdecl __doserrno(void) {
    return &thread_doserrno;
}

errno_t __cdecl _set_doserrno(const unsigned long value) {
    thread_doserrno = value;
    return 0;
}

errno_t __cdecl _get_doserrno(unsigned long* const value) {
    if (value == nullptr) invalid_parameter();
    *value = thread_doserrno;
    return 0;
}

char* __cdecl strerror(const int error_number) {
    char* const message = const_cast<char*>(message_for(error_number));
    return message;
}

errno_t __cdecl strerror_s(char* const buffer, const size_t size, const int error_number) {
    if (buffer == nullptr || size == 0) invalid_parameter();
    const char* const message = message_for(error_number);
    const size_t length = strlen(message);
    size_t copied = length;
    errno_t result = 0;
    if (copied >= size) {
        copied = size - 1;
        result = STRUNCATE;
    }
    memcpy(buffer, message, copied);
    buffer[copied] = '\0';
    return result;
}

int* __cdecl __sys_nerr(void) {
    return &stxlib::windows_libc::sys_nerr_value;
}

char** __cdecl __sys_errlist(void) {
    static_cast<void>(InitOnceExecuteOnce(&stxlib::windows_libc::errlist_once, &stxlib::windows_libc::fill_errlist,
                                          nullptr, nullptr));
    return stxlib::windows_libc::errlist_storage;
}

}  // extern "C"
