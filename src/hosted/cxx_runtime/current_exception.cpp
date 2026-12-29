// The C++ runtime's exception interface (host.hpp): the current exception's
// type. Every phase I target
// uses the Itanium C++ ABI's exception runtime: libc++abi on macOS, Linux
// and, with LLVM MinGW, Windows (FORWARD_PROGRAMME section 4: libc++
// throughout). abi::__cxa_current_exception_type is declared in
// <cxxabi.h> and returns the type_info of the exception being handled, or
// null (libcxxabi/src/cxa_exception.cpp, LLVM llvmorg-22.1.8, lines 602-613,
// read through a web view; to reconfirm at the toolchain pin, and again if
// the pin moves to LLVM 23). FreeBSD's base runtime is libcxxrt, whose
// __cxa_current_exception_type returns the exceptionType of the top of the
// thread's caught list, or null when it is empty, with no check for a
// foreign exception (contrib/libcxxrt/exception.cc, read at FreeBSD
// fb9033d2876d and on stable/15 through the GitHub mirror, line numbers not
// taken). Its __cxa_begin_catch pushes an exception only when its handler
// count is 0, a rethrow negates the count, and __cxa_end_catch pops only
// when the count returns to 0, so the type stays available in a gate's
// handler after a nested `throw;` is caught. FreeBSD 15.2 Debug still
// recorded no type (2026-11-15); the gates now take a standard exception's
// type from its own RTTI (exception_shadow.cpp, finish_record), and this
// function is left for the other exceptions. Both take the ABI's encoded name
// (encoded_type_name): type_info::name(), the mangled name, under the Itanium
// ABI; it is demangled by the reader, never here, since
// __cxa_demangle allocates.

//
// The MSVC target has the Microsoft C++ ABI, whose runtime has neither
// function. With STXlib's own runtime (src/hosted/windows/msvc_runtime,
// GUI_FORMS_MSVC_RUNTIME=OWN, which defines STXLIB_OWN_MSVC_RUNTIME here)
// the current exception's type is the decorated name in its exact
// TypeDescriptor, which the runtime hands out
// (stxlib_msvc_current_exception_type_name); it is demangled here, without
// allocating, for the shapes an exception type takes: a class, struct,
// union or enum, nested in namespaces or classes (".?AVinvalid_argument@std@@"
// is std::invalid_argument). A template, a pointer or a scalar is left
// mangled. Against vcruntime both functions answer as host.hpp allows when
// the runtime cannot say.

#include "hosted/exceptions/selection.hpp"
#include "hosted/host.hpp"

#if !defined(STXLIB_NO_EXCEPTION_RECORDER)
#if defined(STXLIB_OWN_EXCEPTIONS)
extern "C" stxlib::usize stxlib_exception_current_trace(stxlib::uptr* addresses, stxlib::usize capacity) noexcept;
#endif

namespace stxlib::host {

usize current_exception_trace(uptr* const addresses, const usize capacity) noexcept {
#if defined(STXLIB_OWN_EXCEPTIONS)
    const usize result = stxlib_exception_current_trace(addresses, capacity);
    return result;
#else
    static_cast<void>(addresses);
    static_cast<void>(capacity);
    return 0;
#endif
}

} // namespace stxlib::host
#endif

#if defined(_MSC_VER)

#if defined(STXLIB_OWN_MSVC_RUNTIME)
#include "hosted/windows/msvc_runtime/msvc_abi.hpp"
#endif
#if defined(STXLIB_OWN_MSVC_RUNTIME) && !defined(STXLIB_NO_EXCEPTION_RECORDER)
extern "C" const char* stxlib_msvc_current_exception_type_name();
#endif

namespace stxlib::host {

// Under the Microsoft ABI type_info::name() is not the decorated name (libc++
// gives it without its leading '.', vcruntime undecorated); the decorated one
// is the TypeDescriptor's, which the own runtime's type_info is (msvc_abi.hpp),
// and vcruntime's raw_name().
const char* encoded_type_name(const std::type_info& type) noexcept {
#if defined(STXLIB_OWN_MSVC_RUNTIME)
    const char* const result = reinterpret_cast<const msvc_runtime::TypeDescriptor*>(&type)->name;
#else
    const char* const result = type.raw_name();
#endif
    return result;
}

#if !defined(STXLIB_NO_EXCEPTION_RECORDER)
#if defined(STXLIB_OWN_MSVC_RUNTIME)
const char* current_exception_type_name() noexcept {
    const char* const result = stxlib_msvc_current_exception_type_name();
    return result;
}
#else
const char* current_exception_type_name() noexcept { return nullptr; }
#endif
#endif

namespace {

// A decorated name has at most this many names in its scope chain here.
constexpr usize max_scope_names = 16;

struct NamePart final {
    const char* first;
    usize count;
};

} // namespace

// ".?A" then V (class), U (struct), T (union) or W4 (enum), then the
// innermost name and each enclosing scope, each ended by '@', the chain
// ended by a second '@'. The leading '.' is optional: the TypeDescriptor's
// own name has it (the runtime's current_exception_type_name), and
// type_info::name() leaves it out, since libc++ under _LIBCPP_NO_VCRUNTIME
// returns &__decorated_name[1] (libcxx/src/typeinfo.cpp, llvmorg-22.1.0),
// so a standard exception's type, which the gates take from its own RTTI
// (exception_shadow.cpp), reads "?AVinvalid_argument@std@@". A digit names an earlier name of the chain again
// (a back reference). Anything else ("?$" templates, "?A" anonymous
// namespaces, pointers, scalars) is refused with 0.
usize demangle_type_name(const char* const mangled, char* const output, const usize capacity) noexcept {
    if (mangled == nullptr || output == nullptr || capacity == 0) return 0;
    const char* cursor = mangled;
    if (cursor[0] == '.') cursor += 1;
    if (cursor[0] != '?' || cursor[1] != 'A') return 0;
    cursor += 2;
    if (*cursor == 'V' || *cursor == 'U' || *cursor == 'T') {
        cursor += 1;
    } else if (cursor[0] == 'W' && cursor[1] == '4') {
        cursor += 2;
    } else {
        return 0;
    }
    NamePart parts[max_scope_names]{};
    usize part_count = 0;
    while (*cursor != '@') {
        if (*cursor == '\0' || *cursor == '?' || part_count == max_scope_names) return 0;
        if (*cursor >= '0' && *cursor <= '9') {
            const usize earlier = static_cast<usize>(*cursor - '0');
            if (earlier >= part_count) return 0;
            parts[part_count] = parts[earlier];
            part_count += 1;
            cursor += 1;
            continue;
        }
        const char* const first = cursor;
        while (*cursor != '@' && *cursor != '\0') cursor += 1;
        if (*cursor != '@') return 0;
        parts[part_count] = NamePart{first, static_cast<usize>(cursor - first)};
        part_count += 1;
        cursor += 1;
    }
    if (part_count == 0 || cursor[1] != '\0') return 0;
    usize written = 0;
    for (usize index = part_count; index > 0; --index) {
        const NamePart part = parts[index - 1];
        if (index != part_count) {
            if (capacity - written < 2) return written;
            output[written] = ':';
            output[written + 1] = ':';
            written += 2;
        }
        for (usize offset = 0; offset < part.count; ++offset) {
            if (written == capacity) return written;
            output[written] = part.first[offset];
            written += 1;
        }
    }
    return written;
}

} // namespace stxlib::host

#else

#include <cxxabi.h>
#include <cstdlib>
#include <cstring>
#include <typeinfo>

namespace stxlib::host {

const char* encoded_type_name(const std::type_info& type) noexcept {
    const char* const result = type.name();
    return result;
}

// Left out of a build without the exception recorder (STXLIB_EXCEPTIONS
// OFF, CMakeLists.txt), whose objects refer to no part of the exception
// runtime (tools/check_no_exceptions.py).
#if !defined(STXLIB_NO_EXCEPTION_RECORDER)
const char* current_exception_type_name() noexcept {
    const std::type_info* const type = abi::__cxa_current_exception_type();
    if (type == nullptr) return nullptr;
    const char* const result = (*type).name();
    return result;
}
#endif

usize demangle_type_name(const char* const mangled, char* const output, const usize capacity) noexcept {
    if (mangled == nullptr || output == nullptr || capacity == 0) return 0;
    int status = 0;
    // A null buffer makes the runtime allocate the result with malloc
    // (Itanium C++ ABI 3.4, __cxa_demangle); a caller's fixed buffer cannot
    // be passed, since the runtime may realloc it.
    char* const demangled = abi::__cxa_demangle(mangled, nullptr, nullptr, &status);
    if (demangled == nullptr) return 0;
    if (status != 0) {
        std::free(demangled);
        return 0;
    }
    const usize length = std::strlen(demangled);
    const usize kept = length < capacity ? length : capacity;
    std::memcpy(output, demangled, kept);
    std::free(demangled);
    return kept;
}

} // namespace stxlib::host

#endif
