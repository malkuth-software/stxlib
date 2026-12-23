// Descriptors: the io.h layer (Learn, "Low-level I/O") over Win32 handles.
//
// The table is the image's (Microsoft's static C runtime keeps one per image
// too): descriptor n names a handle in this image's library only. 0, 1 and 2
// are the process's standard handles, taken from GetStdHandle when first
// used; _dup2 onto them also sets the standard handle (SetStdHandle), as
// Microsoft's runtime does for a console program. The table grows in blocks
// of 64 up to 8192 descriptors.
//
// Every descriptor is binary: data passes unchanged whatever _O_TEXT,
// _O_BINARY, _O_WTEXT, _O_U16TEXT or _O_U8TEXT says (each is accepted and
// recorded; _setmode returns the recorded one). The one translation is the
// console's: a descriptor on a console writes UTF-8 as UTF-16 through
// WriteConsoleW (a sequence split between two writes is completed by the
// second; an invalid byte becomes U+FFFD) and reads UTF-16 through
// ReadConsoleW as UTF-8, with the console's CR LF as LF and a line that
// starts with Ctrl+Z as the end of input. Redirected handles (files,
// pipes) carry bytes as written.
//
// New handles are inheritable unless _O_NOINHERIT is given, as with
// Microsoft's runtime. _SH_DENYNO also grants FILE_SHARE_DELETE, so a file
// open here can be renamed or deleted by others, as on POSIX.
//
// Locks: an entry's own lock covers its handle, flags and console buffers
// for a read, write, seek or close; table_lock covers the search for a free
// entry and the blocks. A thread that needs both takes the entry's lock
// first. A call checks the entry again once its lock is held, so a
// descriptor closed while the call waited is EBADF, never a freed buffer.
// A single read or write moves at most 0x7FFFFFFF bytes (the count the int
// result can carry); a larger request is a partial transfer.

#include "libc_internal.hpp"

#include <fcntl.h>
#include <io.h>
#include <share.h>
#include <stdarg.h>
#include <string.h>
#include <sys/locking.h>
#include <sys/stat.h>

namespace stxlib::windows_libc {

namespace {

constexpr int block_size = 64;
constexpr int block_count = 128;
constexpr int descriptor_limit = block_size * block_count;
constexpr size_t console_input_capacity = 1024;
// The most one read or write transfers (the int result's range).
constexpr size_t transfer_limit = 0x7FFFFFFF;
constexpr int noinherit_flag = 0x0080;

enum Flags : unsigned {
    open_flag = 1u << 0,
    append_flag = 1u << 1,
    kind_known_flag = 1u << 2,
    console_flag = 1u << 3,
    console_input_end_flag = 1u << 4,
};

struct Descriptor final {
    Lock lock;
    HANDLE handle;
    unsigned flags;
    int mode;
    // UTF-8 bytes of a sequence a console write ended inside.
    unsigned char tail[4];
    int tail_count;
    // A console read ended on a CR whose LF, if any, starts the next read.
    bool carriage_return;
    // A console read's UTF-8 not yet handed out, and a high surrogate whose
    // low half has not arrived.
    char* input;
    size_t input_used;
    size_t input_size;
    wchar_t high_surrogate;
};

constinit Lock table_lock;
constinit Descriptor* blocks[block_count] = {};
constinit bool standard_ready = false;
constinit int permission_mask = 0;

Descriptor* slot(const int descriptor) noexcept {
    if (descriptor < 0 || descriptor >= descriptor_limit) return nullptr;
    Descriptor* const block = __atomic_load_n(&blocks[descriptor / block_size], __ATOMIC_ACQUIRE);
    if (block == nullptr) return nullptr;
    Descriptor* const result = block + descriptor % block_size;
    return result;
}

// Allocates the block holding descriptor; table_lock is held.
Descriptor* ensure_slot(const int descriptor) noexcept {
    if (descriptor < 0 || descriptor >= descriptor_limit) return nullptr;
    const int index = descriptor / block_size;
    if (blocks[index] == nullptr) {
        // Zeroed memory is a valid table: SRWLOCK_INIT is all zero bits and
        // every other member's zero is its closed state.
        Descriptor* const block = static_cast<Descriptor*>(own_zeroed(block_size, sizeof(Descriptor)));
        if (block == nullptr) return nullptr;
        __atomic_store_n(&blocks[index], block, __ATOMIC_RELEASE);
    }
    Descriptor* const result = blocks[index] + descriptor % block_size;
    return result;
}

void install(Descriptor* const entry, HANDLE const handle, const unsigned flags, const int mode) noexcept {
    (*entry).handle = handle;
    (*entry).flags = flags | open_flag;
    (*entry).mode = mode;
    (*entry).tail_count = 0;
    (*entry).carriage_return = false;
    (*entry).input_used = 0;
    (*entry).input_size = 0;
    (*entry).high_surrogate = 0;
}

bool usable(HANDLE const handle) noexcept {
    const bool result = handle != nullptr && handle != INVALID_HANDLE_VALUE;
    return result;
}

// Takes the standard handles into 0, 1 and 2; table_lock is held. The ready
// flag is published after the entries, so a thread that reads it without
// the lock finds them installed.
void ready_standard() noexcept {
    if (__atomic_load_n(&standard_ready, __ATOMIC_RELAXED)) return;
    const DWORD which[3] = {STD_INPUT_HANDLE, STD_OUTPUT_HANDLE, STD_ERROR_HANDLE};
    for (int descriptor = 0; descriptor < 3; ++descriptor) {
        Descriptor* const entry = ensure_slot(descriptor);
        if (entry == nullptr || ((*entry).flags & open_flag) != 0) continue;
        HANDLE const handle = GetStdHandle(which[descriptor]);
        if (usable(handle)) install(entry, handle, 0, _O_TEXT);
    }
    __atomic_store_n(&standard_ready, true, __ATOMIC_RELEASE);
}

Descriptor* open_entry(const int descriptor) noexcept {
    if (!__atomic_load_n(&standard_ready, __ATOMIC_ACQUIRE) && descriptor >= 0 && descriptor < 3) {
        Hold hold(table_lock);
        ready_standard();
    }
    Descriptor* const entry = slot(descriptor);
    if (entry == nullptr || ((*entry).flags & open_flag) == 0) {
        set_errno(EBADF);
        _set_doserrno(0);
        return nullptr;
    }
    return entry;
}

// An open descriptor's entry with its lock held, or none with errno EBADF.
// The entry is checked again under its lock: a close that ran while the
// caller waited leaves none.
Descriptor* held_entry(const int descriptor) noexcept {
    Descriptor* const entry = open_entry(descriptor);
    if (entry == nullptr) return nullptr;
    (*entry).lock.acquire();
    if (((*entry).flags & open_flag) == 0) {
        (*entry).lock.release();
        set_errno(EBADF);
        return nullptr;
    }
    return entry;
}

class EntryHold final {
public:
    explicit EntryHold(const int descriptor) noexcept : entry_(held_entry(descriptor)) {}
    EntryHold(const EntryHold&) = delete;
    EntryHold& operator=(const EntryHold&) = delete;
    ~EntryHold() {
        if (entry_ != nullptr) (*entry_).lock.release();
    }
    [[nodiscard]] Descriptor* get() const noexcept { return entry_; }

private:
    Descriptor* entry_;
};

// The lowest free entry, or null with errno EMFILE; table_lock is held.
Descriptor* lowest_free(int& descriptor) noexcept {
    ready_standard();
    for (int candidate = 0; candidate < descriptor_limit; ++candidate) {
        Descriptor* const entry = ensure_slot(candidate);
        if (entry == nullptr) break;
        if (((*entry).flags & open_flag) != 0) continue;
        descriptor = candidate;
        return entry;
    }
    set_errno(EMFILE);
    return nullptr;
}

// The lowest free descriptor, installed with handle; -1 with EMFILE. The
// entry's lock is taken before table_lock (the order every caller keeps);
// an entry another thread filled meanwhile sends the search round again.
int allocate(HANDLE const handle, const unsigned flags, const int mode) noexcept {
    for (;;) {
        int descriptor = -1;
        Descriptor* entry = nullptr;
        {
            Hold table(table_lock);
            entry = lowest_free(descriptor);
        }
        if (entry == nullptr) return -1;
        Hold entry_hold((*entry).lock);
        Hold table(table_lock);
        if (((*entry).flags & open_flag) != 0) continue;
        install(entry, handle, flags, mode);
        return descriptor;
    }
}

bool is_console(Descriptor& entry) noexcept {
    if ((entry.flags & kind_known_flag) == 0) {
        DWORD console_mode = 0;
        if (GetConsoleMode(entry.handle, &console_mode) != FALSE) entry.flags = entry.flags | console_flag;
        entry.flags = entry.flags | kind_known_flag;
    }
    const bool result = (entry.flags & console_flag) != 0;
    return result;
}

bool write_all(HANDLE const handle, const void* const bytes, const DWORD count) noexcept {
    DWORD done = 0;
    while (done < count) {
        DWORD written = 0;
        // stxc-wait: runtime the C library's write(): it blocks as the descriptor does; C gives it no stop
        if (WriteFile(handle, static_cast<const unsigned char*>(bytes) + done, count - done, &written, nullptr) ==
            FALSE) {
            return false;
        }
        if (written == 0) return false;
        done = done + written;
    }
    return true;
}

// UTF-8 to the console as UTF-16; entry.lock is held.
int write_console(Descriptor& entry, const unsigned char* const bytes, const size_t count) noexcept {
    constexpr size_t unit_capacity = 512;
    wchar_t units[unit_capacity + 2];
    size_t used = 0;
    size_t consumed = 0;
    unsigned char joined[4];
    while (consumed < count || entry.tail_count > 0) {
        Decoded decoded{0, 0};
        size_t taken = 0;
        if (entry.tail_count > 0) {
            int have = entry.tail_count;
            memcpy(joined, entry.tail, static_cast<size_t>(have));
            size_t extra = 0;
            while (have < 4 && consumed + extra < count) {
                joined[have] = bytes[consumed + extra];
                have = have + 1;
                extra = extra + 1;
            }
            decoded = decode_utf8(joined, static_cast<size_t>(have));
            if (decoded.length == 0) {
                // Still incomplete: keep it all for the next write.
                memcpy(entry.tail, joined, static_cast<size_t>(have));
                entry.tail_count = have;
                consumed = count;
                break;
            }
            if (decoded.length < 0) {
                decoded.point = replacement_character;
                decoded.length = 1;
            }
            taken = static_cast<size_t>(decoded.length) - static_cast<size_t>(entry.tail_count);
            if (decoded.length < entry.tail_count) {
                // The invalid lead byte alone is replaced; the rest is retried.
                memmove(entry.tail, entry.tail + 1, static_cast<size_t>(entry.tail_count - 1));
                entry.tail_count = entry.tail_count - 1;
                taken = 0;
            } else {
                entry.tail_count = 0;
            }
        } else {
            decoded = decode_utf8(bytes + consumed, count - consumed);
            if (decoded.length == 0) {
                const size_t rest = count - consumed;
                memcpy(entry.tail, bytes + consumed, rest);
                entry.tail_count = static_cast<int>(rest);
                consumed = count;
                break;
            }
            if (decoded.length < 0) {
                decoded.point = replacement_character;
                decoded.length = 1;
            }
            taken = static_cast<size_t>(decoded.length);
        }
        consumed = consumed + taken;
        used = used + static_cast<size_t>(encode_utf16(decoded.point, units + used));
        if (used >= unit_capacity) {
            DWORD written = 0;
            if (WriteConsoleW(entry.handle, units, static_cast<DWORD>(used), &written, nullptr) == FALSE) {
                set_errno_from_last_error();
                return -1;
            }
            used = 0;
        }
    }
    if (used > 0) {
        DWORD written = 0;
        if (WriteConsoleW(entry.handle, units, static_cast<DWORD>(used), &written, nullptr) == FALSE) {
            set_errno_from_last_error();
            return -1;
        }
    }
    return static_cast<int>(count);
}

enum class Fill { filled, ended, failed };

// One console read into entry.input as UTF-8: filled, ended (end of input),
// or failed with errno set. A CR that ends the read is held until the next
// one shows whether an LF follows it.
Fill fill_console_input(Descriptor& entry) noexcept {
    if (entry.input == nullptr) {
        entry.input = static_cast<char*>(own_zeroed(console_input_capacity, 1));
        if (entry.input == nullptr) {
            set_errno(ENOMEM);
            return Fill::failed;
        }
    }
    constexpr DWORD unit_capacity = 256;
    wchar_t units[unit_capacity];
    DWORD read = 0;
    if (ReadConsoleW(entry.handle, units, unit_capacity, &read, nullptr) == FALSE) {
        set_errno_from_last_error();
        return Fill::failed;
    }
    if (read == 0) return Fill::ended;
    size_t used = 0;
    if (entry.carriage_return) {
        entry.carriage_return = false;
        if (units[0] != L'\n') {
            entry.input[0] = '\r';
            used = 1;
        }
    }
    if (used == 0 && units[0] == 0x1A) {
        entry.flags = entry.flags | console_input_end_flag;
        return Fill::ended;
    }
    for (DWORD index = 0; index < read; ++index) {
        const wchar_t unit = units[index];
        if (unit == L'\r' && index + 1 < read && units[index + 1] == L'\n') continue;
        if (unit == L'\r' && index + 1 == read) {
            if (entry.high_surrogate != 0) {
                entry.high_surrogate = 0;
                used = used + static_cast<size_t>(encode_utf8(replacement_character, entry.input + used));
            }
            entry.carriage_return = true;
            continue;
        }
        char32_t point = unit;
        if (entry.high_surrogate != 0) {
            const wchar_t high = entry.high_surrogate;
            entry.high_surrogate = 0;
            if (unit >= 0xDC00 && unit <= 0xDFFF) {
                point = 0x10000 + ((static_cast<char32_t>(high) - 0xD800) << 10) + (unit - 0xDC00);
            } else {
                used = used + static_cast<size_t>(encode_utf8(replacement_character, entry.input + used));
            }
        }
        if (point >= 0xD800 && point <= 0xDBFF) {
            entry.high_surrogate = unit;
            continue;
        }
        if (point >= 0xDC00 && point <= 0xDFFF) point = replacement_character;
        used = used + static_cast<size_t>(encode_utf8(point, entry.input + used));
    }
    entry.input_used = 0;
    entry.input_size = used;
    return Fill::filled;
}

int read_console(Descriptor& entry, unsigned char* const bytes, const size_t count) noexcept {
    if ((entry.flags & console_input_end_flag) != 0) return 0;
    while (entry.input_used >= entry.input_size) {
        const Fill fill = fill_console_input(entry);
        if (fill == Fill::ended) return 0;
        if (fill == Fill::failed) return -1;
    }
    size_t available = entry.input_size - entry.input_used;
    if (available > count) available = count;
    memcpy(bytes, entry.input + entry.input_used, available);
    entry.input_used = entry.input_used + available;
    return static_cast<int>(available);
}

DWORD share_mode(const int share) noexcept {
    DWORD mode = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
    if (share == _SH_DENYRW) mode = 0;
    if (share == _SH_DENYWR) mode = FILE_SHARE_READ;
    if (share == _SH_DENYRD) mode = FILE_SHARE_WRITE;
    return mode;
}

int recorded_mode(const int flags) noexcept {
    int mode = _O_TEXT;
    const int text_modes[] = {_O_BINARY, _O_WTEXT, _O_U16TEXT, _O_U8TEXT};
    for (const int candidate : text_modes) {
        if ((flags & candidate) != 0) mode = candidate;
    }
    return mode;
}

}  // namespace

HandleHold::HandleHold(const int descriptor) noexcept {
    Descriptor* const entry = held_entry(descriptor);
    if (entry == nullptr) return;
    lock_ = &(*entry).lock;
    handle_ = (*entry).handle;
}

HandleHold::~HandleHold() {
    if (lock_ != nullptr) (*lock_).release();
}

int write_descriptor(const int descriptor, const void* const bytes, const size_t requested) noexcept {
    const EntryHold held(descriptor);
    Descriptor* const entry = held.get();
    if (entry == nullptr) return -1;
    if (requested == 0) return 0;
    const size_t count = requested > transfer_limit ? transfer_limit : requested;
    if (is_console(*entry)) {
        const int written = write_console(*entry, static_cast<const unsigned char*>(bytes), count);
        return written;
    }
    if (((*entry).flags & append_flag) != 0) {
        LARGE_INTEGER zero{};
        static_cast<void>(SetFilePointerEx((*entry).handle, zero, nullptr, FILE_END));
    }
    if (!write_all((*entry).handle, bytes, static_cast<DWORD>(count))) {
        const DWORD error = GetLastError();
        set_errno_from_win32(error);
        if (error == ERROR_DISK_FULL) set_errno(ENOSPC);
        return -1;
    }
    return static_cast<int>(count);
}

int read_descriptor(const int descriptor, void* const bytes, const size_t requested) noexcept {
    const EntryHold held(descriptor);
    Descriptor* const entry = held.get();
    if (entry == nullptr) return -1;
    if (requested == 0) return 0;
    const size_t count = requested > transfer_limit ? transfer_limit : requested;
    if (is_console(*entry)) {
        const int read = read_console(*entry, static_cast<unsigned char*>(bytes), count);
        return read;
    }
    DWORD read = 0;
    // stxc-wait: runtime the C library's read(): it blocks as the descriptor does; C gives it no stop
    if (ReadFile((*entry).handle, bytes, static_cast<DWORD>(count), &read, nullptr) == FALSE) {
        const DWORD error = GetLastError();
        if (error == ERROR_BROKEN_PIPE || error == ERROR_HANDLE_EOF) return 0;
        set_errno_from_win32(error);
        return -1;
    }
    return static_cast<int>(read);
}

int open_descriptor(const wchar_t* const path, const int flags, const int share, const int permission) noexcept {
    if (path == nullptr) {
        set_errno(EINVAL);
        return -1;
    }
    DWORD access = 0;
    switch (flags & 3) {
        case _O_RDONLY: access = GENERIC_READ; break;
        case _O_WRONLY: access = GENERIC_WRITE; break;
        case _O_RDWR: access = GENERIC_READ | GENERIC_WRITE; break;
        default: set_errno(EINVAL); return -1;
    }
    const bool create = (flags & _O_CREAT) != 0;
    const bool exclusive = (flags & _O_EXCL) != 0;
    const bool truncate = (flags & _O_TRUNC) != 0;
    if (truncate && (flags & 3) == _O_RDONLY) {
        set_errno(EINVAL);
        return -1;
    }
    DWORD disposition = OPEN_EXISTING;
    if (create && exclusive) {
        disposition = CREATE_NEW;
    } else if (create && truncate) {
        disposition = CREATE_ALWAYS;
    } else if (create) {
        disposition = OPEN_ALWAYS;
    } else if (truncate) {
        disposition = TRUNCATE_EXISTING;
    }
    DWORD attributes = FILE_ATTRIBUTE_NORMAL;
    if (create && ((permission & ~permission_mask) & _S_IWRITE) == 0) attributes = FILE_ATTRIBUTE_READONLY;
    if ((flags & _O_TEMPORARY) != 0) {
        attributes = attributes | FILE_FLAG_DELETE_ON_CLOSE;
        access = access | DELETE;
    }
    SECURITY_ATTRIBUTES security{};
    security.nLength = sizeof(security);
    security.lpSecurityDescriptor = nullptr;
    security.bInheritHandle = (flags & noinherit_flag) == 0 ? TRUE : FALSE;
    HANDLE const handle = CreateFileW(path, access, share_mode(share), &security, disposition, attributes, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        set_errno_from_last_error();
        return -1;
    }
    const unsigned descriptor_flags = (flags & _O_APPEND) != 0 ? static_cast<unsigned>(append_flag) : 0u;
    const int descriptor = allocate(handle, descriptor_flags, recorded_mode(flags));
    if (descriptor < 0) static_cast<void>(CloseHandle(handle));
    return descriptor;
}

}  // namespace stxlib::windows_libc

namespace libc = stxlib::windows_libc;

extern "C" {

int __cdecl _wsopen(const wchar_t* const path, const int flags, const int share, ...) {
    int permission = _S_IREAD | _S_IWRITE;
    if ((flags & _O_CREAT) != 0) {
        va_list arguments;
        va_start(arguments, share);
        permission = va_arg(arguments, int);
        va_end(arguments);
    }
    const int descriptor = libc::open_descriptor(path, flags, share, permission);
    return descriptor;
}

int __cdecl _sopen(const char* const path, const int flags, const int share, ...) {
    int permission = _S_IREAD | _S_IWRITE;
    if ((flags & _O_CREAT) != 0) {
        va_list arguments;
        va_start(arguments, share);
        permission = va_arg(arguments, int);
        va_end(arguments);
    }
    const libc::WideText wide(path);
    if (wide.get() == nullptr) return -1;
    const int descriptor = libc::open_descriptor(wide.get(), flags, share, permission);
    return descriptor;
}

int __cdecl _wopen(const wchar_t* const path, const int flags, ...) {
    int permission = _S_IREAD | _S_IWRITE;
    if ((flags & _O_CREAT) != 0) {
        va_list arguments;
        va_start(arguments, flags);
        permission = va_arg(arguments, int);
        va_end(arguments);
    }
    const int descriptor = libc::open_descriptor(path, flags, _SH_DENYNO, permission);
    return descriptor;
}

int __cdecl _open(const char* const path, const int flags, ...) {
    int permission = _S_IREAD | _S_IWRITE;
    if ((flags & _O_CREAT) != 0) {
        va_list arguments;
        va_start(arguments, flags);
        permission = va_arg(arguments, int);
        va_end(arguments);
    }
    const libc::WideText wide(path);
    if (wide.get() == nullptr) return -1;
    const int descriptor = libc::open_descriptor(wide.get(), flags, _SH_DENYNO, permission);
    return descriptor;
}

errno_t __cdecl _wsopen_s(int* const descriptor, const wchar_t* const path, const int flags, const int share,
                          const int permission) {
    if (descriptor == nullptr) libc::invalid_parameter();
    *descriptor = libc::open_descriptor(path, flags, share, permission);
    const errno_t status = *descriptor < 0 ? errno : 0;
    return status;
}

errno_t __cdecl _sopen_s(int* const descriptor, const char* const path, const int flags, const int share,
                         const int permission) {
    if (descriptor == nullptr) libc::invalid_parameter();
    *descriptor = -1;
    const libc::WideText wide(path);
    if (wide.get() == nullptr) return errno;
    const errno_t status = _wsopen_s(descriptor, wide.get(), flags, share, permission);
    return status;
}

int __cdecl _creat(const char* const path, const int permission) {
    const int descriptor = _open(path, _O_CREAT | _O_TRUNC | _O_RDWR, permission);
    return descriptor;
}

int __cdecl _wcreat(const wchar_t* const path, const int permission) {
    const int descriptor = _wopen(path, _O_CREAT | _O_TRUNC | _O_RDWR, permission);
    return descriptor;
}

int __cdecl _close(const int descriptor) {
    HANDLE handle = nullptr;
    {
        const libc::EntryHold held(descriptor);
        libc::Descriptor* const entry = held.get();
        if (entry == nullptr) return -1;
        const libc::Hold table(libc::table_lock);
        handle = (*entry).handle;
        (*entry).flags = 0;
        (*entry).handle = nullptr;
        libc::own_release((*entry).input);
        (*entry).input = nullptr;
    }
    if (CloseHandle(handle) == FALSE) {
        libc::set_errno_from_last_error();
        return -1;
    }
    return 0;
}

int __cdecl _read(const int descriptor, void* const buffer, const unsigned count) {
    if (buffer == nullptr && count != 0) libc::invalid_parameter();
    const int read = libc::read_descriptor(descriptor, buffer, count);
    return read;
}

int __cdecl _write(const int descriptor, const void* const buffer, const unsigned count) {
    if (buffer == nullptr && count != 0) libc::invalid_parameter();
    const int written = libc::write_descriptor(descriptor, buffer, count);
    return written;
}

long long __cdecl _lseeki64(const int descriptor, const long long offset, const int origin) {
    const libc::EntryHold held(descriptor);
    libc::Descriptor* const entry = held.get();
    if (entry == nullptr) return -1;
    if (origin != SEEK_SET && origin != SEEK_CUR && origin != SEEK_END) {
        libc::set_errno(EINVAL);
        return -1;
    }
    if (GetFileType((*entry).handle) != FILE_TYPE_DISK) {
        libc::set_errno(ESPIPE);
        return -1;
    }
    LARGE_INTEGER distance{};
    distance.QuadPart = offset;
    LARGE_INTEGER position{};
    const DWORD method = origin == SEEK_SET ? FILE_BEGIN : (origin == SEEK_CUR ? FILE_CURRENT : FILE_END);
    if (SetFilePointerEx((*entry).handle, distance, &position, method) == FALSE) {
        libc::set_errno_from_last_error();
        return -1;
    }
    (*entry).flags = (*entry).flags & ~static_cast<unsigned>(libc::console_input_end_flag);
    return position.QuadPart;
}

long __cdecl _lseek(const int descriptor, const long offset, const int origin) {
    const long long position = _lseeki64(descriptor, offset, origin);
    if (position > 0x7FFFFFFF) {
        libc::set_errno(EINVAL);
        return -1;
    }
    return static_cast<long>(position);
}

long long __cdecl _telli64(const int descriptor) {
    const long long position = _lseeki64(descriptor, 0, SEEK_CUR);
    return position;
}

long __cdecl _tell(const int descriptor) {
    const long position = _lseek(descriptor, 0, SEEK_CUR);
    return position;
}

long long __cdecl _filelengthi64(const int descriptor) {
    const libc::HandleHold held(descriptor);
    HANDLE const handle = held.handle();
    if (handle == INVALID_HANDLE_VALUE) return -1;
    LARGE_INTEGER size{};
    if (GetFileSizeEx(handle, &size) == FALSE) {
        libc::set_errno_from_last_error();
        return -1;
    }
    return size.QuadPart;
}

long __cdecl _filelength(const int descriptor) {
    const long long length = _filelengthi64(descriptor);
    if (length > 0x7FFFFFFF) {
        libc::set_errno(EINVAL);
        return -1;
    }
    return static_cast<long>(length);
}

errno_t __cdecl _chsize_s(const int descriptor, const long long size) {
    const libc::EntryHold held(descriptor);
    libc::Descriptor* const entry = held.get();
    if (entry == nullptr) return EBADF;
    if (size < 0) {
        libc::set_errno(EINVAL);
        return EINVAL;
    }
    LARGE_INTEGER zero{};
    LARGE_INTEGER saved{};
    if (SetFilePointerEx((*entry).handle, zero, &saved, FILE_CURRENT) == FALSE) {
        libc::set_errno_from_last_error();
        return errno;
    }
    LARGE_INTEGER target{};
    target.QuadPart = size;
    errno_t status = 0;
    if (SetFilePointerEx((*entry).handle, target, nullptr, FILE_BEGIN) == FALSE ||
        SetEndOfFile((*entry).handle) == FALSE) {
        libc::set_errno_from_last_error();
        status = errno;
    }
    static_cast<void>(SetFilePointerEx((*entry).handle, saved, nullptr, FILE_BEGIN));
    return status;
}

int __cdecl _chsize(const int descriptor, const long size) {
    const errno_t status = _chsize_s(descriptor, size);
    const int result = status == 0 ? 0 : -1;
    return result;
}

int __cdecl _commit(const int descriptor) {
    const libc::HandleHold held(descriptor);
    HANDLE const handle = held.handle();
    if (handle == INVALID_HANDLE_VALUE) return -1;
    // stxc-wait: runtime the C library's _commit(): flushing the file is the call's purpose
    if (FlushFileBuffers(handle) == FALSE) {
        libc::set_errno_from_last_error();
        return -1;
    }
    return 0;
}

}  // extern "C"

namespace stxlib::windows_libc {

namespace {

// A duplicate of descriptor's handle with its kept flags and mode, taken
// under its lock; false with errno set.
struct Copy final {
    HANDLE handle;
    unsigned flags;
    int mode;
};
bool copy_of(const int descriptor, Copy& copy) noexcept {
    const EntryHold held(descriptor);
    Descriptor* const entry = held.get();
    if (entry == nullptr) return false;
    HANDLE const process = GetCurrentProcess();
    if (DuplicateHandle(process, (*entry).handle, process, &copy.handle, 0, TRUE, DUPLICATE_SAME_ACCESS) == FALSE) {
        set_errno_from_last_error();
        return false;
    }
    copy.flags = (*entry).flags & static_cast<unsigned>(append_flag);
    copy.mode = (*entry).mode;
    return true;
}

}  // namespace

}  // namespace stxlib::windows_libc

extern "C" {

int __cdecl _dup(const int descriptor) {
    libc::Copy copy{};
    if (!libc::copy_of(descriptor, copy)) return -1;
    const int result = libc::allocate(copy.handle, copy.flags, copy.mode);
    if (result < 0) static_cast<void>(CloseHandle(copy.handle));
    return result;
}

int __cdecl _dup2(const int descriptor, const int target) {
    if (libc::open_entry(descriptor) == nullptr) return -1;
    if (target < 0 || target >= libc::descriptor_limit) {
        libc::set_errno(EBADF);
        return -1;
    }
    if (target == descriptor) return 0;
    libc::Copy copy{};
    if (!libc::copy_of(descriptor, copy)) return -1;
    libc::Descriptor* destination = nullptr;
    {
        const libc::Hold table(libc::table_lock);
        libc::ready_standard();
        destination = libc::ensure_slot(target);
    }
    if (destination == nullptr) {
        static_cast<void>(CloseHandle(copy.handle));
        libc::set_errno(ENOMEM);
        return -1;
    }
    HANDLE previous = nullptr;
    {
        const libc::Hold destination_hold((*destination).lock);
        const libc::Hold table(libc::table_lock);
        if (((*destination).flags & libc::open_flag) != 0) previous = (*destination).handle;
        libc::own_release((*destination).input);
        (*destination).input = nullptr;
        libc::install(destination, copy.handle, copy.flags, copy.mode);
    }
    if (previous != nullptr) static_cast<void>(CloseHandle(previous));
    if (target < 3) {
        const DWORD which[3] = {STD_INPUT_HANDLE, STD_OUTPUT_HANDLE, STD_ERROR_HANDLE};
        static_cast<void>(SetStdHandle(which[target], copy.handle));
    }
    return 0;
}

int __cdecl _isatty(const int descriptor) {
    const libc::HandleHold held(descriptor);
    HANDLE const handle = held.handle();
    if (handle == INVALID_HANDLE_VALUE) return 0;
    const int result = GetFileType(handle) == FILE_TYPE_CHAR ? 1 : 0;
    return result;
}

int __cdecl _setmode(const int descriptor, const int mode) {
    const libc::EntryHold held(descriptor);
    libc::Descriptor* const entry = held.get();
    if (entry == nullptr) return -1;
    if (mode != _O_TEXT && mode != _O_BINARY && mode != _O_WTEXT && mode != _O_U16TEXT && mode != _O_U8TEXT) {
        libc::set_errno(EINVAL);
        return -1;
    }
    const int previous = (*entry).mode;
    (*entry).mode = mode;
    return previous;
}

// The handle itself goes out: what the caller does with it after the call is
// the caller's, as with the Microsoft library.
intptr_t __cdecl _get_osfhandle(const int descriptor) {
    const libc::HandleHold held(descriptor);
    HANDLE const handle = held.handle();
    return reinterpret_cast<intptr_t>(handle);
}

int __cdecl _open_osfhandle(const intptr_t handle, const int flags) {
    HANDLE const native = reinterpret_cast<HANDLE>(handle);
    if (!libc::usable(native)) {
        libc::set_errno(EBADF);
        return -1;
    }
    const unsigned descriptor_flags = (flags & _O_APPEND) != 0 ? static_cast<unsigned>(libc::append_flag) : 0u;
    const int descriptor = libc::allocate(native, descriptor_flags, libc::recorded_mode(flags));
    return descriptor;
}

int __cdecl _eof(const int descriptor) {
    const long long position = _telli64(descriptor);
    if (position < 0) return -1;
    const long long length = _filelengthi64(descriptor);
    if (length < 0) return -1;
    const int result = position >= length ? 1 : 0;
    return result;
}

int __cdecl _locking(const int descriptor, const int mode, const long count) {
    if (count < 0) {
        libc::set_errno(EINVAL);
        return -1;
    }
    const long long start = _telli64(descriptor);
    if (start < 0) return -1;
    OVERLAPPED region{};
    region.Offset = static_cast<DWORD>(static_cast<unsigned long long>(start) & 0xFFFFFFFFu);
    region.OffsetHigh = static_cast<DWORD>(static_cast<unsigned long long>(start) >> 32);
    const DWORD length = static_cast<DWORD>(count);
    if (mode == _LK_UNLCK) {
        const libc::HandleHold held(descriptor);
        HANDLE const handle = held.handle();
        if (handle == INVALID_HANDLE_VALUE) return -1;
        if (UnlockFileEx(handle, 0, length, 0, &region) == FALSE) {
            libc::set_errno(EACCES);
            return -1;
        }
        return 0;
    }
    const DWORD flags = LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY;
    const int attempts = mode == _LK_LOCK || mode == _LK_RLCK ? 10 : 1;
    if (mode != _LK_LOCK && mode != _LK_RLCK && mode != _LK_NBLCK && mode != _LK_NBRLCK) {
        libc::set_errno(EINVAL);
        return -1;
    }
    // The entry is held for each attempt only, never across the sleep
    // between attempts: other calls on the descriptor go on meanwhile. Each
    // attempt takes the entry again, so a descriptor closed during a sleep
    // ends the retries with EBADF (the hold sets it).
    for (int attempt = 0; attempt < attempts; ++attempt) {
        {
            const libc::HandleHold held(descriptor);
            HANDLE const handle = held.handle();
            if (handle == INVALID_HANDLE_VALUE) return -1;
            if (LockFileEx(handle, flags, 0, length, 0, &region) != FALSE) return 0;
        }
        if (attempt + 1 < attempts) Sleep(1000);
    }
    libc::set_errno(attempts > 1 ? EDEADLK : EACCES);
    return -1;
}

int __cdecl _umask(const int mask) {
    const int previous = __atomic_exchange_n(&libc::permission_mask, mask & (_S_IREAD | _S_IWRITE), __ATOMIC_ACQ_REL);
    return previous;
}

errno_t __cdecl _umask_s(const int mask, int* const previous) {
    if (previous == nullptr || (mask & ~(_S_IREAD | _S_IWRITE)) != 0) libc::invalid_parameter();
    *previous = _umask(mask);
    return 0;
}

int __cdecl _pipe(int* const descriptors, const unsigned size, const int text_mode) {
    if (descriptors == nullptr) libc::invalid_parameter();
    SECURITY_ATTRIBUTES security{};
    security.nLength = sizeof(security);
    security.lpSecurityDescriptor = nullptr;
    security.bInheritHandle = (text_mode & libc::noinherit_flag) == 0 ? TRUE : FALSE;
    HANDLE reader = nullptr;
    HANDLE writer = nullptr;
    if (CreatePipe(&reader, &writer, &security, size) == FALSE) {
        libc::set_errno_from_last_error();
        return -1;
    }
    const int mode = libc::recorded_mode(text_mode);
    const int read_end = libc::allocate(reader, 0, mode);
    if (read_end < 0) {
        static_cast<void>(CloseHandle(reader));
        static_cast<void>(CloseHandle(writer));
        return -1;
    }
    const int write_end = libc::allocate(writer, 0, mode);
    if (write_end < 0) {
        static_cast<void>(_close(read_end));
        static_cast<void>(CloseHandle(writer));
        return -1;
    }
    descriptors[0] = read_end;
    descriptors[1] = write_end;
    return 0;
}

}  // extern "C"
