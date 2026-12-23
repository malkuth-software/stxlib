// The environment: getenv and its Microsoft relatives over the process's
// environment block (GetEnvironmentVariableW, SetEnvironmentVariableW), so
// every image, and every thread, sees one environment, as with ucrtbase.dll.
// Names and values are UTF-8 in the narrow functions.
//
// getenv returns storage the library keeps per name read: the value the
// latest call saw and the one before it. A pointer a thread obtained stays
// readable after another thread changes the variable once; the value before
// that is freed (C17 7.22.4.6 lets a later call overwrite the result). The
// cost is two strings per name a program reads.

#include "libc_internal.hpp"

#include <string.h>

namespace stxlib::windows_libc {

namespace {

// One name's kept values: the latest getenv saw, and the one before it.
template <class Unit>
struct Entry final {
    Entry* next;
    Unit* name;
    Unit* value;
    Unit* previous;
};

constinit Lock cache_lock;
constinit Entry<char>* narrow_cache = nullptr;
constinit Entry<wchar_t>* wide_cache = nullptr;

}  // namespace

wchar_t* read_variable(const wchar_t* const name) noexcept {
    DWORD capacity = 256;
    for (;;) {
        wchar_t* const value = static_cast<wchar_t*>(own_allocate(capacity * sizeof(wchar_t)));
        if (value == nullptr) {
            set_errno(ENOMEM);
            return nullptr;
        }
        SetLastError(ERROR_SUCCESS);
        const DWORD length = GetEnvironmentVariableW(name, value, capacity);
        if (length == 0 && GetLastError() == ERROR_ENVVAR_NOT_FOUND) {
            own_release(value);
            return nullptr;
        }
        if (length < capacity) {
            value[length] = L'\0';
            return value;
        }
        own_release(value);
        capacity = length + 1;
    }
}

namespace {

bool valid_name(const wchar_t* const name) noexcept {
    const bool result = name != nullptr && name[0] != L'\0' && wcschr(name, L'=') == nullptr;
    return result;
}

// Sets or (value null or empty) removes a variable; 0 or an errno value.
int write_variable(const wchar_t* const name, const wchar_t* const value) noexcept {
    if (!valid_name(name)) return EINVAL;
    const wchar_t* const stored = value == nullptr || value[0] == L'\0' ? nullptr : value;
    if (SetEnvironmentVariableW(name, stored) == FALSE) {
        const DWORD error = GetLastError();
        if (stored == nullptr && error == ERROR_ENVVAR_NOT_FOUND) return 0;
        return errno_from_win32(error);
    }
    return 0;
}

int write_assignment(const wchar_t* const assignment) noexcept {
    if (assignment == nullptr) return EINVAL;
    const wchar_t* const equals = wcschr(assignment, L'=');
    if (equals == nullptr || equals == assignment) return EINVAL;
    const size_t name_length = static_cast<size_t>(equals - assignment);
    wchar_t* const name = static_cast<wchar_t*>(own_allocate((name_length + 1) * sizeof(wchar_t)));
    if (name == nullptr) return ENOMEM;
    memcpy(name, assignment, name_length * sizeof(wchar_t));
    name[name_length] = L'\0';
    const int status = write_variable(name, equals + 1);
    own_release(name);
    return status;
}

template <class Unit>
size_t text_length(const Unit* const text) noexcept {
    size_t length = 0;
    while (text[length] != 0) length = length + 1;
    return length;
}

template <class Unit>
bool same_text(const Unit* const left, const Unit* const right) noexcept {
    size_t index = 0;
    while (left[index] == right[index]) {
        if (left[index] == 0) return true;
        index = index + 1;
    }
    return false;
}

// text as kept storage, or null with ENOMEM.
template <class Unit>
Unit* kept_copy(const Unit* const text) noexcept {
    const size_t units = text_length(text) + 1;
    Unit* const copy = static_cast<Unit*>(own_zeroed(units, sizeof(Unit)));
    if (copy != nullptr) memcpy(copy, text, units * sizeof(Unit));
    return copy;
}

// value (from malloc, always freed here) as name's kept storage in cache:
// an equal kept value is returned; a new one replaces the latest, which
// becomes the previous (the one before is freed). Null with ENOMEM.
template <class Unit>
Unit* keep(Entry<Unit>*& cache, const Unit* const name, Unit* const value) noexcept {
    const Hold hold(cache_lock);
    for (Entry<Unit>* entry = cache; entry != nullptr; entry = (*entry).next) {
        if (!same_text((*entry).name, name)) continue;
        if (same_text((*entry).value, value)) {
            own_release(value);
            return (*entry).value;
        }
        if ((*entry).previous != nullptr && same_text((*entry).previous, value)) {
            own_release(value);
            Unit* const swapped = (*entry).previous;
            (*entry).previous = (*entry).value;
            (*entry).value = swapped;
            return swapped;
        }
        Unit* const latest = kept_copy(value);
        own_release(value);
        if (latest == nullptr) return nullptr;
        own_release((*entry).previous);
        (*entry).previous = (*entry).value;
        (*entry).value = latest;
        return latest;
    }
    Entry<Unit>* const entry = static_cast<Entry<Unit>*>(own_zeroed(1, sizeof(Entry<Unit>)));
    Unit* const name_copy = kept_copy(name);
    Unit* const value_copy = kept_copy(value);
    own_release(value);
    if (entry == nullptr || name_copy == nullptr || value_copy == nullptr) {
        own_release(entry);
        own_release(name_copy);
        own_release(value_copy);
        set_errno(ENOMEM);
        return nullptr;
    }
    (*entry).next = cache;
    (*entry).name = name_copy;
    (*entry).value = value_copy;
    (*entry).previous = nullptr;
    cache = entry;
    return value_copy;
}

// The narrow value of a variable as kept storage, or null.
char* cached_narrow(const char* const name) noexcept {
    const WideText wide_name(name);
    if (wide_name.get() == nullptr) return nullptr;
    wchar_t* const wide_value = read_variable(wide_name.get());
    if (wide_value == nullptr) return nullptr;
    char* const value = narrow(wide_value);
    own_release(wide_value);
    if (value == nullptr) return nullptr;
    char* const kept = keep(narrow_cache, name, value);
    return kept;
}

wchar_t* cached_wide(const wchar_t* const name) noexcept {
    wchar_t* const value = read_variable(name);
    if (value == nullptr) return nullptr;
    wchar_t* const kept = keep(wide_cache, name, value);
    return kept;
}

// The UTF-16 units of a block built from narrow entries, terminators and
// the block's last included; false when an entry is not valid UTF-8.
bool narrow_block_units(const char* const* const entries, size_t& units) noexcept {
    units = 1;
    for (size_t index = 0; entries[index] != nullptr; ++index) {
        const int needed = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, entries[index], -1, nullptr, 0);
        if (needed <= 0) return false;
        units = units + static_cast<size_t>(needed);
    }
    return true;
}

}  // namespace

wchar_t* environment_block_from(const char* const* const entries) noexcept {
    if (entries == nullptr) return nullptr;
    size_t units = 0;
    if (!narrow_block_units(entries, units)) {
        set_errno(EILSEQ);
        return nullptr;
    }
    wchar_t* const block = static_cast<wchar_t*>(own_allocate((units + 1) * sizeof(wchar_t)));
    if (block == nullptr) {
        set_errno(ENOMEM);
        return nullptr;
    }
    size_t offset = 0;
    for (size_t index = 0; entries[index] != nullptr; ++index) {
        const int written = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, entries[index], -1, block + offset,
                                                static_cast<int>(units - offset));
        offset = offset + static_cast<size_t>(written);
    }
    block[offset] = L'\0';
    if (offset == 0) block[1] = L'\0';
    return block;
}

wchar_t* environment_block_from(const wchar_t* const* const entries) noexcept {
    if (entries == nullptr) return nullptr;
    size_t units = 1;
    for (size_t index = 0; entries[index] != nullptr; ++index) units = units + text_length(entries[index]) + 1;
    wchar_t* const block = static_cast<wchar_t*>(own_allocate((units + 1) * sizeof(wchar_t)));
    if (block == nullptr) {
        set_errno(ENOMEM);
        return nullptr;
    }
    size_t offset = 0;
    for (size_t index = 0; entries[index] != nullptr; ++index) {
        const size_t length = text_length(entries[index]) + 1;
        memcpy(block + offset, entries[index], length * sizeof(wchar_t));
        offset = offset + length;
    }
    block[offset] = L'\0';
    if (offset == 0) block[1] = L'\0';
    return block;
}

}  // namespace stxlib::windows_libc

namespace libc = stxlib::windows_libc;

extern "C" {

char* __cdecl getenv(const char* const name) {
    if (name == nullptr) libc::invalid_parameter();
    char* const value = libc::cached_narrow(name);
    return value;
}

wchar_t* __cdecl _wgetenv(const wchar_t* const name) {
    if (name == nullptr) libc::invalid_parameter();
    wchar_t* const value = libc::cached_wide(name);
    return value;
}

errno_t __cdecl getenv_s(size_t* const required, char* const buffer, const rsize_t size, const char* const name) {
    if (required == nullptr || name == nullptr || (buffer == nullptr && size != 0)) libc::invalid_parameter();
    *required = 0;
    if (buffer != nullptr) buffer[0] = '\0';
    const char* const value = libc::cached_narrow(name);
    if (value == nullptr) return 0;
    const size_t needed = strlen(value) + 1;
    *required = needed;
    if (buffer == nullptr) return 0;
    if (needed > size) {
        libc::set_errno(ERANGE);
        return ERANGE;
    }
    memcpy(buffer, value, needed);
    return 0;
}

errno_t __cdecl _wgetenv_s(size_t* const required, wchar_t* const buffer, const size_t size,
                           const wchar_t* const name) {
    if (required == nullptr || name == nullptr || (buffer == nullptr && size != 0)) libc::invalid_parameter();
    *required = 0;
    if (buffer != nullptr) buffer[0] = L'\0';
    const wchar_t* const value = libc::cached_wide(name);
    if (value == nullptr) return 0;
    const size_t needed = wcslen(value) + 1;
    *required = needed;
    if (buffer == nullptr) return 0;
    if (needed > size) {
        libc::set_errno(ERANGE);
        return ERANGE;
    }
    memcpy(buffer, value, needed * sizeof(wchar_t));
    return 0;
}

errno_t __cdecl _dupenv_s(char** const buffer, size_t* const size, const char* const name) {
    if (buffer == nullptr || name == nullptr) libc::invalid_parameter();
    *buffer = nullptr;
    if (size != nullptr) *size = 0;
    const char* const value = libc::cached_narrow(name);
    if (value == nullptr) return 0;
    const size_t needed = strlen(value) + 1;
    char* const copy = static_cast<char*>(libc::own_allocate(needed));
    if (copy == nullptr) {
        libc::set_errno(ENOMEM);
        return ENOMEM;
    }
    memcpy(copy, value, needed);
    *buffer = copy;
    if (size != nullptr) *size = needed;
    return 0;
}

errno_t __cdecl _wdupenv_s(wchar_t** const buffer, size_t* const size, const wchar_t* const name) {
    if (buffer == nullptr || name == nullptr) libc::invalid_parameter();
    *buffer = nullptr;
    if (size != nullptr) *size = 0;
    wchar_t* const value = libc::read_variable(name);
    if (value == nullptr) return 0;
    *buffer = value;
    if (size != nullptr) *size = wcslen(value) + 1;
    return 0;
}

int __cdecl _wputenv(const wchar_t* const assignment) {
    const int status = libc::write_assignment(assignment);
    if (status != 0) {
        libc::set_errno(status);
        return -1;
    }
    return 0;
}

int __cdecl _putenv(const char* const assignment) {
    const libc::WideText wide(assignment);
    if (wide.get() == nullptr) return -1;
    const int status = _wputenv(wide.get());
    return status;
}

errno_t __cdecl _wputenv_s(const wchar_t* const name, const wchar_t* const value) {
    if (name == nullptr || value == nullptr) libc::invalid_parameter();
    const int status = libc::write_variable(name, value);
    if (status != 0) libc::set_errno(status);
    return status;
}

errno_t __cdecl _putenv_s(const char* const name, const char* const value) {
    if (name == nullptr || value == nullptr) libc::invalid_parameter();
    const libc::WideText wide_name(name);
    const libc::WideText wide_value(value);
    if (wide_name.get() == nullptr || wide_value.get() == nullptr) return errno;
    const errno_t status = _wputenv_s(wide_name.get(), wide_value.get());
    return status;
}

}  // extern "C"
