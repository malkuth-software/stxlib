// Files and directories by name (Learn: "_access", "_chmod", "_unlink",
// "remove", "rename", "_mkdir", "_rmdir", "_chdir", "_getcwd", "_fullpath",
// "_stat", "_fstat", "_utime", "_futime", "_findfirst", "_findnext",
// "_findclose", "_mktemp", "tmpnam") over the wide Win32 calls. Narrow paths
// are UTF-8; results are UTF-8.
//
// Behaviour kept from Microsoft's runtime: rename does not replace an
// existing target (errno EEXIST, the mapping of ERROR_ALREADY_EXISTS; Learn
// names EACCES); remove deletes files only; the stat mode marks
// a file read-only through _S_IWRITE, executable by its extension (.exe,
// .com, .bat, .cmd), and copies the owner bits to group and others; st_dev
// and st_rdev are the drive number (0 for A:); st_ino, st_uid and st_gid
// are 0; st_nlink is 1. stat follows symbolic links (the file is opened);
// directories open with FILE_FLAG_BACKUP_SEMANTICS.

#include "libc_internal.hpp"

#include <direct.h>
#include <io.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/utime.h>

namespace stxlib::windows_libc {

namespace {

// Copies wide into narrow storage of size bytes as UTF-8; false (errno
// ERANGE) when it does not fit.
bool store_narrow(const wchar_t* const wide, char* const out, const size_t size) noexcept {
    if (size == 0 || size > 0x7FFFFFFF) {
        set_errno(ERANGE);
        return false;
    }
    const int bytes = WideCharToMultiByte(CP_UTF8, 0, wide, -1, out, static_cast<int>(size), nullptr, nullptr);
    if (bytes <= 0) {
        out[0] = '\0';
        set_errno(ERANGE);
        return false;
    }
    return true;
}

// A Win32 call returning a wide string of unknown length into a new buffer.
// Returns null with errno set.
wchar_t* current_directory() noexcept {
    const DWORD needed = GetCurrentDirectoryW(0, nullptr);
    if (needed == 0) {
        set_errno_from_last_error();
        return nullptr;
    }
    wchar_t* const buffer = static_cast<wchar_t*>(own_allocate(static_cast<size_t>(needed) * sizeof(wchar_t)));
    if (buffer == nullptr) {
        set_errno(ENOMEM);
        return nullptr;
    }
    const DWORD length = GetCurrentDirectoryW(needed, buffer);
    if (length == 0 || length >= needed) {
        own_release(buffer);
        set_errno_from_last_error();
        return nullptr;
    }
    return buffer;
}

wchar_t* full_path(const wchar_t* const relative) noexcept {
    const DWORD needed = GetFullPathNameW(relative, 0, nullptr, nullptr);
    if (needed == 0) {
        set_errno_from_last_error();
        return nullptr;
    }
    wchar_t* const buffer = static_cast<wchar_t*>(own_allocate(static_cast<size_t>(needed) * sizeof(wchar_t)));
    if (buffer == nullptr) {
        set_errno(ENOMEM);
        return nullptr;
    }
    const DWORD length = GetFullPathNameW(relative, needed, buffer, nullptr);
    if (length == 0 || length >= needed) {
        own_release(buffer);
        set_errno_from_last_error();
        return nullptr;
    }
    return buffer;
}

int fail_with_last_error() noexcept {
    set_errno_from_last_error();
    return -1;
}

bool executable_name(const wchar_t* const path) noexcept {
    const wchar_t* const dot = wcsrchr(path, L'.');
    if (dot == nullptr) return false;
    const wchar_t* const extensions[] = {L".exe", L".com", L".bat", L".cmd"};
    for (const wchar_t* const extension : extensions) {
        if (_wcsicmp(dot, extension) == 0) return true;
    }
    return false;
}

int drive_number(const wchar_t* const path) noexcept {
    wchar_t letter = 0;
    if (path != nullptr && path[0] != L'\0' && path[1] == L':') {
        letter = path[0];
    } else {
        wchar_t* const here = current_directory();
        if (here != nullptr && here[0] != L'\0' && here[1] == L':') letter = here[0];
        own_release(here);
    }
    if (letter >= L'a' && letter <= L'z') letter = static_cast<wchar_t>(letter - L'a' + L'A');
    const int number = letter >= L'A' && letter <= L'Z' ? letter - L'A' : 0;
    return number;
}

unsigned short mode_bits(const DWORD attributes, const bool executable) noexcept {
    unsigned mode = (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0 ? (_S_IFDIR | _S_IEXEC) : _S_IFREG;
    mode = mode | _S_IREAD;
    if ((attributes & FILE_ATTRIBUTE_READONLY) == 0) mode = mode | _S_IWRITE;
    if (executable) mode = mode | _S_IEXEC;
    const unsigned owner = mode & 0700u;
    mode = mode | (owner >> 3) | (owner >> 6);
    return static_cast<unsigned short>(mode);
}

struct Status final {
    unsigned short mode;
    int device;
    int64_t size;
    int64_t access;
    int64_t modify;
    int64_t change;
};

void from_information(const BY_HANDLE_FILE_INFORMATION& information, const bool executable, Status& status) noexcept {
    status.mode = mode_bits(information.dwFileAttributes, executable);
    status.size = (static_cast<int64_t>(information.nFileSizeHigh) << 32) | information.nFileSizeLow;
    status.access = seconds_from_filetime(information.ftLastAccessTime);
    status.modify = seconds_from_filetime(information.ftLastWriteTime);
    status.change = seconds_from_filetime(information.ftCreationTime);
}

bool status_of_path(const wchar_t* const path, Status& status) noexcept {
    if (path == nullptr || path[0] == L'\0') {
        set_errno(ENOENT);
        return false;
    }
    HANDLE const handle =
        CreateFileW(path, FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                    OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        set_errno_from_last_error();
        return false;
    }
    BY_HANDLE_FILE_INFORMATION information{};
    const bool read = GetFileInformationByHandle(handle, &information) != FALSE;
    if (!read) set_errno_from_last_error();
    static_cast<void>(CloseHandle(handle));
    if (!read) return false;
    from_information(information, executable_name(path), status);
    status.device = drive_number(path);
    return true;
}

bool status_of_descriptor(const int descriptor, Status& status) noexcept {
    const HandleHold held(descriptor);
    HANDLE const handle = held.handle();
    if (handle == INVALID_HANDLE_VALUE) return false;
    status = Status{};
    const DWORD type = GetFileType(handle);
    if (type == FILE_TYPE_CHAR || type == FILE_TYPE_PIPE) {
        status.mode = static_cast<unsigned short>(type == FILE_TYPE_CHAR ? _S_IFCHR : _S_IFIFO);
        status.mode = static_cast<unsigned short>(status.mode | _S_IREAD | _S_IWRITE);
        return true;
    }
    BY_HANDLE_FILE_INFORMATION information{};
    if (GetFileInformationByHandle(handle, &information) == FALSE) {
        set_errno_from_last_error();
        return false;
    }
    from_information(information, false, status);
    return true;
}

template <class Target>
void fill_stat(const Status& status, Target* const out) noexcept {
    memset(out, 0, sizeof(Target));
    (*out).st_dev = static_cast<_dev_t>(status.device);
    (*out).st_rdev = static_cast<_dev_t>(status.device);
    (*out).st_ino = 0;
    (*out).st_mode = status.mode;
    (*out).st_nlink = 1;
    (*out).st_size = static_cast<decltype(Target::st_size)>(status.size);
    (*out).st_atime = status.access;
    (*out).st_mtime = status.modify;
    (*out).st_ctime = status.change;
}

// The 32-bit size forms refuse a size they cannot hold (Learn: EOVERFLOW).
bool fits_32(const Status& status) noexcept {
    if (status.size > 0x7FFFFFFF) {
        set_errno(EOVERFLOW);
        return false;
    }
    return true;
}

int set_times(HANDLE const handle, const __utimbuf64* const times) noexcept {
    FILETIME access{};
    FILETIME modify{};
    if (times == nullptr) {
        GetSystemTimeAsFileTime(&modify);
        access = modify;
    } else {
        access = filetime_from_seconds((*times).actime);
        modify = filetime_from_seconds((*times).modtime);
    }
    if (SetFileTime(handle, nullptr, &access, &modify) == FALSE) return fail_with_last_error();
    return 0;
}

// _finddata conversion: Microsoft's attribute bits are the Win32 ones
// (normal reads as 0), the times are seconds, the name UTF-8.
template <class Target, class Size>
bool fill_found(const WIN32_FIND_DATAW& found, Target* const out) noexcept {
    (*out).attrib = found.dwFileAttributes == FILE_ATTRIBUTE_NORMAL ? 0u : found.dwFileAttributes;
    (*out).time_create = seconds_from_filetime(found.ftCreationTime);
    (*out).time_access = seconds_from_filetime(found.ftLastAccessTime);
    (*out).time_write = seconds_from_filetime(found.ftLastWriteTime);
    const uint64_t size = (static_cast<uint64_t>(found.nFileSizeHigh) << 32) | found.nFileSizeLow;
    (*out).size = static_cast<Size>(size);
    if constexpr (sizeof((*out).name[0]) == 1) {
        if (!store_narrow(found.cFileName, (*out).name, sizeof((*out).name))) {
            set_errno(ENAMETOOLONG);
            return false;
        }
    } else {
        memcpy((*out).name, found.cFileName, sizeof((*out).name));
    }
    return true;
}

template <class Target, class Size>
intptr_t find_first(const wchar_t* const pattern, Target* const out) noexcept {
    if (pattern == nullptr || out == nullptr) invalid_parameter();
    WIN32_FIND_DATAW found{};
    HANDLE const handle =
        FindFirstFileExW(pattern, FindExInfoBasic, &found, FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
    if (handle == INVALID_HANDLE_VALUE) {
        const DWORD error = GetLastError();
        set_errno_from_win32(error);
        if (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND || error == ERROR_NO_MORE_FILES) {
            set_errno(ENOENT);
        }
        return -1;
    }
    if (!fill_found<Target, Size>(found, out)) {
        static_cast<void>(FindClose(handle));
        return -1;
    }
    return reinterpret_cast<intptr_t>(handle);
}

template <class Target, class Size>
int find_next(const intptr_t search, Target* const out) noexcept {
    if (out == nullptr) invalid_parameter();
    WIN32_FIND_DATAW found{};
    if (FindNextFileW(reinterpret_cast<HANDLE>(search), &found) == FALSE) {
        const DWORD error = GetLastError();
        set_errno_from_win32(error);
        if (error == ERROR_NO_MORE_FILES) set_errno(ENOENT);
        return -1;
    }
    const int status = fill_found<Target, Size>(found, out) ? 0 : -1;
    return status;
}

template <class Unit>
size_t unit_length(const Unit* const text) noexcept {
    size_t length = 0;
    while (text[length] != 0) length = length + 1;
    return length;
}

bool exists(const wchar_t* const path) noexcept {
    const bool result = GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES;
    return result;
}

// _mktemp's rule (Learn, "_mktemp"): the six trailing X become a letter
// and the process id's last five digits; the first letter from 'a' that
// names no existing file is taken.
template <class Unit>
Unit* make_temporary_name(Unit* const name_template, const size_t size_limit) noexcept {
    if (name_template == nullptr) {
        set_errno(EINVAL);
        return nullptr;
    }
    const size_t length = unit_length(name_template);
    if (length < 6 || length + 1 > size_limit) {
        set_errno(EINVAL);
        return nullptr;
    }
    Unit* const tail = name_template + length - 6;
    for (int index = 0; index < 6; ++index) {
        if (tail[index] != static_cast<Unit>('X')) {
            set_errno(EINVAL);
            return nullptr;
        }
    }
    unsigned number = GetCurrentProcessId() % 100000u;
    for (int index = 5; index >= 1; --index) {
        tail[index] = static_cast<Unit>('0' + number % 10);
        number = number / 10;
    }
    for (Unit letter = static_cast<Unit>('a'); letter <= static_cast<Unit>('z'); letter = letter + 1) {
        tail[0] = letter;
        bool taken = false;
        if constexpr (sizeof(Unit) == 1) {
            const WideText wide(reinterpret_cast<const char*>(name_template));
            if (wide.get() == nullptr) return nullptr;
            taken = exists(wide.get());
        } else {
            taken = exists(reinterpret_cast<const wchar_t*>(name_template));
        }
        if (!taken) return name_template;
    }
    set_errno(EEXIST);
    name_template[0] = 0;
    return nullptr;
}

constinit thread_local char temporary_name_storage[L_tmpnam] = {};
constinit uint32_t temporary_counter = 0;

// A name in the temporary directory that names no file yet.
errno_t temporary_name(char* const buffer, const size_t size) noexcept {
    wchar_t directory[MAX_PATH + 1];
    const DWORD length = GetTempPathW(MAX_PATH + 1, directory);
    if (length == 0 || length > MAX_PATH) {
        set_errno_from_last_error();
        return errno;
    }
    for (int attempt = 0; attempt < 1000; ++attempt) {
        const uint32_t serial = __atomic_add_fetch(&temporary_counter, 1, __ATOMIC_RELAXED);
        wchar_t name[MAX_PATH + 40];
        memcpy(name, directory, static_cast<size_t>(length) * sizeof(wchar_t));
        size_t used = length;
        const wchar_t* const prefix = L"stx";
        for (size_t index = 0; prefix[index] != L'\0'; ++index) name[used++] = prefix[index];
        const uint64_t parts[2] = {GetCurrentProcessId(), static_cast<uint64_t>(serial)};
        for (const uint64_t part : parts) {
            wchar_t digits[20];
            int count = 0;
            uint64_t value = part;
            do {
                const unsigned digit = static_cast<unsigned>(value % 16);
                digits[count++] = static_cast<wchar_t>(digit < 10 ? L'0' + digit : L'a' + digit - 10);
                value = value / 16;
            } while (value != 0);
            while (count > 0) name[used++] = digits[--count];
            name[used++] = L'.';
        }
        name[used++] = L't';
        name[used++] = L'm';
        name[used++] = L'p';
        name[used] = L'\0';
        if (exists(name)) continue;
        if (!store_narrow(name, buffer, size)) return ERANGE;
        return 0;
    }
    set_errno(EEXIST);
    return EEXIST;
}

}  // namespace

}  // namespace stxlib::windows_libc

namespace libc = stxlib::windows_libc;

extern "C" {

int __cdecl _waccess(const wchar_t* const path, const int mode) {
    if (path == nullptr) libc::invalid_parameter();
    if ((mode & ~6) != 0) {
        libc::set_errno(EINVAL);
        return -1;
    }
    const DWORD attributes = GetFileAttributesW(path);
    if (attributes == INVALID_FILE_ATTRIBUTES) return libc::fail_with_last_error();
    if ((mode & 2) != 0 && (attributes & FILE_ATTRIBUTE_READONLY) != 0 &&
        (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0) {
        libc::set_errno(EACCES);
        return -1;
    }
    return 0;
}

int __cdecl _access(const char* const path, const int mode) {
    const libc::WideText wide(path);
    if (wide.get() == nullptr) return -1;
    const int result = _waccess(wide.get(), mode);
    return result;
}

errno_t __cdecl _waccess_s(const wchar_t* const path, const int mode) {
    const errno_t status = _waccess(path, mode) == 0 ? 0 : errno;
    return status;
}

errno_t __cdecl _access_s(const char* const path, const int mode) {
    const errno_t status = _access(path, mode) == 0 ? 0 : errno;
    return status;
}

int __cdecl _wchmod(const wchar_t* const path, const int permission) {
    if (path == nullptr) libc::invalid_parameter();
    const DWORD attributes = GetFileAttributesW(path);
    if (attributes == INVALID_FILE_ATTRIBUTES) return libc::fail_with_last_error();
    DWORD changed = attributes;
    if ((permission & _S_IWRITE) != 0) {
        changed = changed & ~static_cast<DWORD>(FILE_ATTRIBUTE_READONLY);
    } else {
        changed = changed | FILE_ATTRIBUTE_READONLY;
    }
    if (changed != attributes && SetFileAttributesW(path, changed) == FALSE) return libc::fail_with_last_error();
    return 0;
}

int __cdecl _chmod(const char* const path, const int permission) {
    const libc::WideText wide(path);
    if (wide.get() == nullptr) return -1;
    const int result = _wchmod(wide.get(), permission);
    return result;
}

int __cdecl _wunlink(const wchar_t* const path) {
    if (path == nullptr) libc::invalid_parameter();
    if (DeleteFileW(path) == FALSE) return libc::fail_with_last_error();
    return 0;
}

int __cdecl _unlink(const char* const path) {
    const libc::WideText wide(path);
    if (wide.get() == nullptr) return -1;
    const int result = _wunlink(wide.get());
    return result;
}

int __cdecl _wremove(const wchar_t* const path) {
    const int result = _wunlink(path);
    return result;
}

int __cdecl remove(const char* const path) {
    const int result = _unlink(path);
    return result;
}

int __cdecl _wrename(const wchar_t* const old_path, const wchar_t* const new_path) {
    if (old_path == nullptr || new_path == nullptr) libc::invalid_parameter();
    if (MoveFileExW(old_path, new_path, MOVEFILE_COPY_ALLOWED) == FALSE) return libc::fail_with_last_error();
    return 0;
}

int __cdecl rename(const char* const old_path, const char* const new_path) {
    const libc::WideText wide_old(old_path);
    const libc::WideText wide_new(new_path);
    if (wide_old.get() == nullptr || wide_new.get() == nullptr) return -1;
    const int result = _wrename(wide_old.get(), wide_new.get());
    return result;
}

int __cdecl _wmkdir(const wchar_t* const path) {
    if (path == nullptr) libc::invalid_parameter();
    if (CreateDirectoryW(path, nullptr) == FALSE) return libc::fail_with_last_error();
    return 0;
}

int __cdecl _mkdir(const char* const path) {
    const libc::WideText wide(path);
    if (wide.get() == nullptr) return -1;
    const int result = _wmkdir(wide.get());
    return result;
}

int __cdecl _wrmdir(const wchar_t* const path) {
    if (path == nullptr) libc::invalid_parameter();
    if (RemoveDirectoryW(path) == FALSE) return libc::fail_with_last_error();
    return 0;
}

int __cdecl _rmdir(const char* const path) {
    const libc::WideText wide(path);
    if (wide.get() == nullptr) return -1;
    const int result = _wrmdir(wide.get());
    return result;
}

int __cdecl _wchdir(const wchar_t* const path) {
    if (path == nullptr) libc::invalid_parameter();
    if (SetCurrentDirectoryW(path) == FALSE) return libc::fail_with_last_error();
    return 0;
}

int __cdecl _chdir(const char* const path) {
    const libc::WideText wide(path);
    if (wide.get() == nullptr) return -1;
    const int result = _wchdir(wide.get());
    return result;
}

wchar_t* __cdecl _wgetcwd(wchar_t* const buffer, const int size) {
    wchar_t* const here = libc::current_directory();
    if (here == nullptr) return nullptr;
    const size_t needed = wcslen(here) + 1;
    if (buffer == nullptr) {
        wchar_t* const handed = libc::hand_out(here, size > 0 ? static_cast<size_t>(size) : 0);
        libc::own_release(here);
        return handed;
    }
    if (size <= 0 || needed > static_cast<size_t>(size)) {
        libc::own_release(here);
        libc::set_errno(ERANGE);
        return nullptr;
    }
    memcpy(buffer, here, needed * sizeof(wchar_t));
    libc::own_release(here);
    return buffer;
}

char* __cdecl _getcwd(char* const buffer, const int size) {
    wchar_t* const here = libc::current_directory();
    if (here == nullptr) return nullptr;
    char* const narrow = libc::narrow(here);
    libc::own_release(here);
    if (narrow == nullptr) return nullptr;
    const size_t needed = strlen(narrow) + 1;
    if (buffer == nullptr) {
        char* const handed = libc::hand_out(narrow, size > 0 ? static_cast<size_t>(size) : 0);
        libc::own_release(narrow);
        return handed;
    }
    if (size <= 0 || needed > static_cast<size_t>(size)) {
        libc::own_release(narrow);
        libc::set_errno(ERANGE);
        return nullptr;
    }
    memcpy(buffer, narrow, needed);
    libc::own_release(narrow);
    return buffer;
}

wchar_t* __cdecl _wfullpath(wchar_t* const absolute, const wchar_t* const relative, const size_t size) {
    const wchar_t* const source = relative == nullptr || relative[0] == L'\0' ? L"." : relative;
    wchar_t* const full = libc::full_path(source);
    if (full == nullptr) return nullptr;
    if (absolute == nullptr) {
        wchar_t* const handed = libc::hand_out(full, 0);
        libc::own_release(full);
        return handed;
    }
    const size_t needed = wcslen(full) + 1;
    if (needed > size) {
        libc::own_release(full);
        libc::set_errno(ERANGE);
        return nullptr;
    }
    memcpy(absolute, full, needed * sizeof(wchar_t));
    libc::own_release(full);
    return absolute;
}

char* __cdecl _fullpath(char* const absolute, const char* const relative, const size_t size) {
    const libc::WideText wide(relative == nullptr || relative[0] == '\0' ? "." : relative);
    if (wide.get() == nullptr) return nullptr;
    wchar_t* const full = libc::full_path(wide.get());
    if (full == nullptr) return nullptr;
    char* const narrow = libc::narrow(full);
    libc::own_release(full);
    if (narrow == nullptr) return nullptr;
    if (absolute == nullptr) {
        char* const handed = libc::hand_out(narrow, 0);
        libc::own_release(narrow);
        return handed;
    }
    const size_t needed = strlen(narrow) + 1;
    if (needed > size) {
        libc::own_release(narrow);
        libc::set_errno(ERANGE);
        return nullptr;
    }
    memcpy(absolute, narrow, needed);
    libc::own_release(narrow);
    return absolute;
}

int __cdecl _wstat64(const wchar_t* const path, struct _stat64* const status) {
    if (path == nullptr || status == nullptr) libc::invalid_parameter();
    libc::Status found{};
    if (!libc::status_of_path(path, found)) return -1;
    libc::fill_stat(found, status);
    return 0;
}

int __cdecl _wstat64i32(const wchar_t* const path, struct _stat64i32* const status) {
    if (path == nullptr || status == nullptr) libc::invalid_parameter();
    libc::Status found{};
    if (!libc::status_of_path(path, found) || !libc::fits_32(found)) return -1;
    libc::fill_stat(found, status);
    return 0;
}

int __cdecl _stat64(const char* const path, struct _stat64* const status) {
    const libc::WideText wide(path);
    if (wide.get() == nullptr) return -1;
    const int result = _wstat64(wide.get(), status);
    return result;
}

int __cdecl _stat64i32(const char* const path, struct _stat64i32* const status) {
    const libc::WideText wide(path);
    if (wide.get() == nullptr) return -1;
    const int result = _wstat64i32(wide.get(), status);
    return result;
}

int __cdecl _fstat64(const int descriptor, struct _stat64* const status) {
    if (status == nullptr) libc::invalid_parameter();
    libc::Status found{};
    if (!libc::status_of_descriptor(descriptor, found)) return -1;
    libc::fill_stat(found, status);
    return 0;
}

int __cdecl _fstat64i32(const int descriptor, struct _stat64i32* const status) {
    if (status == nullptr) libc::invalid_parameter();
    libc::Status found{};
    if (!libc::status_of_descriptor(descriptor, found) || !libc::fits_32(found)) return -1;
    libc::fill_stat(found, status);
    return 0;
}

int __cdecl _wutime64(const wchar_t* const path, struct __utimbuf64* const times) {
    if (path == nullptr) libc::invalid_parameter();
    HANDLE const handle = CreateFileW(path, FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                      nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (handle == INVALID_HANDLE_VALUE) return libc::fail_with_last_error();
    const int result = libc::set_times(handle, times);
    static_cast<void>(CloseHandle(handle));
    return result;
}

int __cdecl _utime64(const char* const path, struct __utimbuf64* const times) {
    const libc::WideText wide(path);
    if (wide.get() == nullptr) return -1;
    const int result = _wutime64(wide.get(), times);
    return result;
}

int __cdecl _futime64(const int descriptor, struct __utimbuf64* const times) {
    const libc::HandleHold held(descriptor);
    HANDLE const handle = held.handle();
    if (handle == INVALID_HANDLE_VALUE) return -1;
    const int result = libc::set_times(handle, times);
    return result;
}

intptr_t __cdecl _wfindfirst64(const wchar_t* const pattern, struct _wfinddata64_t* const found) {
    const intptr_t result = libc::find_first<struct _wfinddata64_t, long long>(pattern, found);
    return result;
}

intptr_t __cdecl _wfindfirst64i32(const wchar_t* const pattern, struct _wfinddata64i32_t* const found) {
    const intptr_t result = libc::find_first<struct _wfinddata64i32_t, unsigned long>(pattern, found);
    return result;
}

intptr_t __cdecl _findfirst64(const char* const pattern, struct _finddata64_t* const found) {
    const libc::WideText wide(pattern);
    if (wide.get() == nullptr) return -1;
    const intptr_t result = libc::find_first<struct _finddata64_t, long long>(wide.get(), found);
    return result;
}

intptr_t __cdecl _findfirst64i32(const char* const pattern, struct _finddata64i32_t* const found) {
    const libc::WideText wide(pattern);
    if (wide.get() == nullptr) return -1;
    const intptr_t result = libc::find_first<struct _finddata64i32_t, unsigned long>(wide.get(), found);
    return result;
}

int __cdecl _wfindnext64(const intptr_t search, struct _wfinddata64_t* const found) {
    const int result = libc::find_next<struct _wfinddata64_t, long long>(search, found);
    return result;
}

int __cdecl _wfindnext64i32(const intptr_t search, struct _wfinddata64i32_t* const found) {
    const int result = libc::find_next<struct _wfinddata64i32_t, unsigned long>(search, found);
    return result;
}

int __cdecl _findnext64(const intptr_t search, struct _finddata64_t* const found) {
    const int result = libc::find_next<struct _finddata64_t, long long>(search, found);
    return result;
}

int __cdecl _findnext64i32(const intptr_t search, struct _finddata64i32_t* const found) {
    const int result = libc::find_next<struct _finddata64i32_t, unsigned long>(search, found);
    return result;
}

int __cdecl _findclose(const intptr_t search) {
    if (FindClose(reinterpret_cast<HANDLE>(search)) == FALSE) return libc::fail_with_last_error();
    return 0;
}

char* __cdecl _mktemp(char* const name_template) {
    char* const result = libc::make_temporary_name(name_template, static_cast<size_t>(-1));
    return result;
}

wchar_t* __cdecl _wmktemp(wchar_t* const name_template) {
    wchar_t* const result = libc::make_temporary_name(name_template, static_cast<size_t>(-1));
    return result;
}

errno_t __cdecl _mktemp_s(char* const name_template, const size_t size) {
    if (name_template == nullptr || size == 0) libc::invalid_parameter();
    const errno_t status = libc::make_temporary_name(name_template, size) == nullptr ? errno : 0;
    return status;
}

errno_t __cdecl _wmktemp_s(wchar_t* const name_template, const size_t size) {
    if (name_template == nullptr || size == 0) libc::invalid_parameter();
    const errno_t status = libc::make_temporary_name(name_template, size) == nullptr ? errno : 0;
    return status;
}

char* __cdecl tmpnam(char* const buffer) {
    char* const target = buffer == nullptr ? libc::temporary_name_storage : buffer;
    if (libc::temporary_name(target, L_tmpnam) != 0) return nullptr;
    return target;
}

errno_t __cdecl tmpnam_s(char* const buffer, const rsize_t size) {
    if (buffer == nullptr || size == 0) libc::invalid_parameter();
    const errno_t status = libc::temporary_name(buffer, size);
    return status;
}

}  // extern "C"
