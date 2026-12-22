// Windows' unwind tables (.pdata and .xdata), read by us: which entry holds
// an address, where its catch table is, and which images are ours.
//
// Formats: Microsoft Learn, "x64 exception handling" and "ARM64 exception
// handling"; the PE headers, "PE Format". Leaving a frame is in
// step_windows_<arch>.cpp.
//
// Which images are ours. The image holding this copy of the runtime always
// is, whether that is a program, a library under a foreign program, or the
// shared runtime itself; the linker names it (__ImageBase). Another image is
// ours when it carries our startup library's mark and either the program
// does too, so that all of them use the program's records (runtime.hpp,
// ProcessRuntime), or it reaches this very copy. Nothing is registered, so
// loading, unloading and other threads need no care: the loader's own list
// is asked (RtlPcToFileHeader), and an image with a frame on this stack
// cannot be going away.

#include "hosted/exceptions/reading.hpp"
#include "hosted/exceptions/windows_entries.hpp"

#if defined(STXLIB_OWN_EXCEPTIONS) && defined(_MSC_VER)

#include "hosted/exceptions/microsoft.hpp"
#include "hosted/windows/msvc_runtime/system_interim.h"

extern "C" const stxlib::Byte __ImageBase;

namespace stxlib::exceptions {

namespace {

// PE offsets, from the start of the image or of the PE signature.
constexpr usize signature_offset_field = 0x3c;
constexpr usize section_count_field = 6;
constexpr usize optional_size_field = 20;
constexpr usize optional_header = 24;
constexpr usize image_size_field = optional_header + 56;
constexpr usize exception_directory = optional_header + 112 + 3 * 8;
constexpr usize section_header_bytes = 40;
constexpr usize section_address_field = 12;

// The mark's section, or null for an image without one.
const ModuleMark* find_mark(const uptr base) noexcept {
    const uptr headers = base + read_at<u32>(base + signature_offset_field);
    const u32 count = read_at<u16>(headers + section_count_field);
    uptr section = headers + optional_header + read_at<u16>(headers + optional_size_field);
    for (u32 index = 0; index < count; ++index) {
        if (__builtin_memcmp(reinterpret_cast<const void*>(section), module_mark_section, sizeof(module_mark_section)) == 0) {
            const ModuleMark* const mark =
                reinterpret_cast<const ModuleMark*>(base + read_at<u32>(section + section_address_field));
            return (*mark).magic == module_mark_magic ? mark : nullptr;
        }
        section += section_header_bytes;
    }
    return nullptr;
}

} // namespace

ProgramRuntime find_program_runtime() noexcept {
    ProgramRuntime result{};
    const ModuleMark* const mark = find_mark(reinterpret_cast<uptr>(GetModuleHandleW(nullptr)));
    if (mark == nullptr) return result;
    result.runtime = static_cast<const ProcessRuntime*>((*mark).runtime());
    result.terminate = (*mark).terminate;
    return result;
}

bool find_module(const uptr address, Module& module) noexcept {
    void* found = nullptr;
    if (RtlPcToFileHeader(reinterpret_cast<void*>(address), &found) == nullptr) return false;
    const uptr base = reinterpret_cast<uptr>(found);
    const uptr headers = base + read_at<u32>(base + signature_offset_field);
    module.low = base;
    module.high = base + read_at<u32>(headers + image_size_field);
    module.base = base;
    module.table = reinterpret_cast<const Byte*>(base + read_at<u32>(headers + exception_directory));
    module.table_bytes = read_at<u32>(headers + exception_directory + 4);
    module.handler = 0;
    module.ours = false;
    if (found == static_cast<const void*>(&__ImageBase)) {
        module.handler = reinterpret_cast<uptr>(&__stx_personality_v1);
        module.ours = true;
        return true;
    }
    const ModuleMark* const mark = find_mark(base);
    if (mark == nullptr) return true;
    if (!in_program_of_ours() && (*mark).runtime() != stxlib_exception_runtime_identity()) return true;
    module.handler = reinterpret_cast<uptr>((*mark).personality);
    module.ours = true;
    return true;
}

namespace {

// The last entry that starts at or before `wanted`, or null.
const Byte* last_entry_before(const Module& module, const u32 wanted, const usize entry_bytes) noexcept {
    usize low = 0;
    usize high = module.table_bytes / entry_bytes;
    while (low < high) {
        const usize middle = low + (high - low) / 2;
        if (read_at<u32>(module.table + middle * entry_bytes) <= wanted) {
            low = middle + 1;
        } else {
            high = middle;
        }
    }
    return low == 0 ? nullptr : module.table + (low - 1) * entry_bytes;
}

} // namespace

#if defined(_M_ARM64)

// A function over a megabyte is split into several entries, each covering
// the largest length the format holds but the last. The compiler writes the
// catch table after the last one's codes only, and an entry does not say
// where its function starts, so such a function's handlers cannot be found.
// Its frames can still be left. (LLVM's MCWin64EH.cpp writes them so.)
constexpr u32 largest_length = 0x3ffff;

// Whether the entry before this one is a full part ending where this begins.
bool continues_split_function(const Module& module, const Byte* const entry) noexcept {
    if (entry == module.table) return false;
    const u32 begin = read_at<u32>(entry - 8);
    const u32 data = read_at<u32>(entry - 4);
    if ((data & 3) != 0) return false;
    const u32 length = read_at<u32>(module.base + data) & largest_length;
    return length == largest_length && begin + length * 4 == read_at<u32>(entry);
}

bool find_frame(const Module& module, const uptr address, Frame& frame) noexcept {
    const u32 wanted = static_cast<u32>(address - module.base);
    const Byte* const entry = last_entry_before(module, wanted, 8);
    if (entry == nullptr) return false;
    const u32 begin = read_at<u32>(entry);
    const u32 data = read_at<u32>(entry + 4);
    frame = Frame{};
    frame.start = module.base + begin;
    const u32 form = data & 3;
    if (form == 3) return false; // reserved
    if (form != 0) {
        // 1: a whole function; 2: a fragment of one, whose prologue is
        // elsewhere. An address after a call is past the prologue in both.
        frame.encoding = data;
        return wanted - begin < ((data >> 2) & 0x7ff) * 4;
    }
    const Byte* const record = reinterpret_cast<const Byte*>(module.base + data);
    const Arm64Record read = read_arm64_record(record);
    if (wanted - begin >= read.length * 4) return false;
    frame.unwind = record;
    if (!read.has_handler) return true;
    const Byte* const handler = read.codes + read.code_bytes;
    if (module.base + read_at<u32>(handler) != module.handler) return true;
    if (read.length == largest_length || continues_split_function(module, entry)) return false;
    frame.catches = handler + 4;
    return true;
}

Arm64Record read_arm64_record(const Byte* const record) noexcept {
    const u32 header = read_at<u32>(record);
    const Byte* next = record + 4;
    u32 epilogues = (header >> 22) & 31;
    u32 words = header >> 27;
    if (epilogues == 0 && words == 0) { // counts too large for the header
        const u32 more = read_at<u32>(next);
        next += 4;
        epilogues = more & 0xffff;
        words = (more >> 16) & 0xff;
    }
    const bool one_epilogue_packed = (header & (static_cast<u32>(1) << 21)) != 0;
    if (!one_epilogue_packed) next += static_cast<usize>(epilogues) * 4;
    Arm64Record result{};
    result.length = header & largest_length;
    result.has_handler = (header & (static_cast<u32>(1) << 20)) != 0;
    result.codes = next;
    result.code_bytes = static_cast<usize>(words) * 4;
    return result;
}

#else

// An entry may stand for a part of a function: it is chained to the entry
// of the part that saved more registers, in the end the one with the
// prologue. That one gives the function's start and its catch table; the
// walk out of the frame goes through all of them.
bool find_frame(const Module& module, const uptr address, Frame& frame) noexcept {
    const u32 wanted = static_cast<u32>(address - module.base);
    const Byte* entry = last_entry_before(module, wanted, x64_entry_bytes);
    if (entry == nullptr || wanted >= read_at<u32>(entry + 4)) return false;
    frame = Frame{};
    frame.unwind = reinterpret_cast<const Byte*>(module.base + read_at<u32>(entry + 8));
    const Byte* information = frame.unwind;
    while (is_chained(information)) {
        entry = chained_entry(information);
        information = reinterpret_cast<const Byte*>(module.base + read_at<u32>(entry + 8));
    }
    frame.start = module.base + read_at<u32>(entry);
    const u32 flags = static_cast<u32>(information[0]) >> 3;
    if ((flags & (x64_exception_handler | x64_unwind_handler)) == 0) return true;
    const Byte* const handler = after_x64_codes(information);
    if (module.base + read_at<u32>(handler) == module.handler) frame.catches = handler + 4;
    return true;
}

#endif

} // namespace stxlib::exceptions

#endif
