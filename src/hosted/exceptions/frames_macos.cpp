// Apple's compact unwind table (arm64), read by us: the linker's
// __TEXT,__unwind_info, one 32-bit encoding per run of functions, with
// __eh_frame behind it for the functions an encoding cannot describe. The
// layout and the encodings are Apple's <mach-o/compact_unwind_encoding.h>.
//
// Which images are ours: the one holding this runtime (the linker names its
// header, __dso_handle), whether a program or a library under a foreign
// program; and, where the program's images share one runtime
// (STXLIB_STATE_SHARED), the ones linked directly to that library. The
// loader is asked each time, so loading and unloading need no care.

#include "hosted/exceptions/itanium.hpp"
#include "hosted/exceptions/reading.hpp"
#include "hosted/exceptions/signed_return.hpp"

#if defined(STXLIB_OWN_EXCEPTIONS) && defined(__APPLE__)

#if !defined(__aarch64__)
#error "STXlib's exception runtime on Apple is written for arm64"
#endif

#include "stxlib/detail/early_exit.hpp"

#include <dlfcn.h>
#include <mach-o/compact_unwind_encoding.h>
#include <mach-o/getsect.h>
#include <mach-o/loader.h>

extern "C" const mach_header_64 __dso_handle __attribute__((visibility("hidden")));

namespace stxlib::exceptions {

namespace {

#if defined(STXLIB_STATE_SHARED)

// The image's load commands are walked as bytes: each command's head is
// read out where it lies, and the walk steps by its cmdsize, so no step
// forms a pointer to a command.

// The name an image was linked by, or null: its load command's text.
const char* command_name(const Byte* const command, const u32 kind) noexcept {
    if (read_at<load_command>(command).cmd != kind) return nullptr;
    const dylib_command library = read_at<dylib_command>(command);
    return reinterpret_cast<const char*>(command + library.dylib.name.offset);
}

const Byte* first_command(const mach_header_64& header) noexcept {
    return reinterpret_cast<const Byte*>(&header + 1);
}

const Byte* next_command(const Byte* const command) noexcept {
    return command + read_at<load_command>(command).cmdsize;
}

bool links_this_runtime(const mach_header_64& other) noexcept {
    const char* own = nullptr;
    const Byte* command = first_command(__dso_handle);
    for (u32 index = 0; index < __dso_handle.ncmds && own == nullptr; ++index) {
        own = command_name(command, LC_ID_DYLIB);
        command = next_command(command);
    }
    if (own == nullptr) return false;
    command = first_command(other);
    for (u32 index = 0; index < other.ncmds; ++index) {
        const char* const linked = command_name(command, LC_LOAD_DYLIB);
        if (linked != nullptr && __builtin_strcmp(linked, own) == 0) return true;
        command = next_command(command);
    }
    return false;
}

#endif

void describe(const mach_header_64& header, Module& module) noexcept {
    unsigned long text_bytes = 0;
    const u8* const text = getsegmentdata(&header, SEG_TEXT, &text_bytes);
    module.base = reinterpret_cast<uptr>(&header);
    module.low = reinterpret_cast<uptr>(text);
    module.high = module.low + text_bytes;
    unsigned long bytes = 0;
    module.table = getsectiondata(&header, SEG_TEXT, "__unwind_info", &bytes);
    module.table_bytes = bytes;
    module.dwarf = getsectiondata(&header, SEG_TEXT, "__eh_frame", &bytes);
}

// The address of the system's __objc_personality_v0; 0 until found.
constinit std::atomic<uptr> systems_objective_c{0};

} // namespace

Personality find_systems_objective_c() noexcept {
    const uptr known = systems_objective_c.load(std::memory_order_acquire);
    if (known != 0) return reinterpret_cast<Personality>(known);
    // By its library: this runtime defines the name too, and an image that
    // links it need not link Objective-C.
    STXLIB_EARLY_EXIT_NONE("dlopen of a loaded library runs no initialiser, and dlsym calls nothing");
    void* const library = dlopen("/usr/lib/libobjc.A.dylib", RTLD_LAZY | RTLD_NOLOAD);
    if (library == nullptr) return nullptr;
    const uptr found = reinterpret_cast<uptr>(dlsym(library, "__objc_personality_v0"));
    systems_objective_c.store(found, std::memory_order_release);
    return reinterpret_cast<Personality>(found);
}

// Objective-C++ functions name a personality of their own, whose tables have
// the same form: C++ clauses match as ours do, Objective-C's class clauses
// never match a C++ exception, and @catch (...) takes any.
bool reads_catch_table(const uptr personality) noexcept {
    if (personality == 0) return false;
    if (personality == reinterpret_cast<uptr>(&__gxx_personality_v0)) return true;
    if (personality == reinterpret_cast<uptr>(&__objc_personality_v0)) return true;
    return personality == reinterpret_cast<uptr>(find_systems_objective_c());
}

bool find_module(const uptr address, Module& module) noexcept {
    describe(__dso_handle, module);
    module.ours = true;
    if (address >= module.low && address < module.high) return true;
    Dl_info information{};
    STXLIB_EARLY_EXIT_NONE("dladdr neither unwinds nor calls back");
    if (dladdr(reinterpret_cast<const void*>(address), &information) == 0) return false;
    const mach_header_64& header = *static_cast<const mach_header_64*>(information.dli_fbase);
    describe(header, module);
    module.ours = false;
#if defined(STXLIB_STATE_SHARED)
    module.ours = links_this_runtime(header);
#endif
    return address >= module.low && address < module.high;
}

namespace {

// The table's parts, each a run of 32-bit fields.
struct IndexEntry final {
    u32 function; // the first function, an image offset
    u32 page;     // the second level, a table offset; 0 for no functions
    u32 catches;  // this entry's first catch table, a table offset
};
struct RegularEntry final {
    u32 function;
    u32 encoding;
};
struct CatchEntry final {
    u32 function;
    u32 table;
};
struct Located final {
    u32 function{0};
    u32 encoding{0};
};

// The first of [0, count) whose function offset exceeds `wanted`, for
// entries of `stride` bytes; `mask` leaves the offset of a compressed one.
u32 first_after(const Byte* const entries, const u32 count, const usize stride, const u32 mask, const u32 base,
                const u32 wanted) noexcept {
    u32 low = 0;
    u32 high = count;
    while (low < high) {
        const u32 middle = low + (high - low) / 2;
        if (base + (read_at<u32>(entries + middle * stride) & mask) <= wanted) {
            low = middle + 1;
        } else {
            high = middle;
        }
    }
    return low;
}

bool find_in_page(const Byte* const table, const IndexEntry& index, const u32 wanted, Located& out) noexcept {
    const Byte* const page = table + index.page;
    const Byte* const entries = page + read_at<u16>(page + 4);
    const u32 count = read_at<u16>(page + 6);
    if (read_at<u32>(page) == UNWIND_SECOND_LEVEL_REGULAR) {
        const u32 after = first_after(entries, count, sizeof(RegularEntry), u32_max, 0, wanted);
        if (after == 0) return false;
        const RegularEntry found = read_at<RegularEntry>(entries + (after - 1) * sizeof(RegularEntry));
        out = Located{found.function, found.encoding};
        return true;
    }
    constexpr u32 offset_mask = 0x00ffffff;
    const u32 after = first_after(entries, count, 4, offset_mask, index.function, wanted);
    if (after == 0) return false;
    const u32 entry = read_at<u32>(entries + static_cast<usize>(after - 1) * 4);
    const u32 which = entry >> 24;
    const u32 common_offset = read_at<u32>(table + 4);
    const u32 common_count = read_at<u32>(table + 8);
    out.function = index.function + (entry & offset_mask);
    const Byte* const own_encodings = page + read_at<u16>(page + 8);
    out.encoding = which < common_count ? read_at<u32>(table + common_offset + static_cast<usize>(which) * 4)
                                        : read_at<u32>(own_encodings + static_cast<usize>(which - common_count) * 4);
    return true;
}

const Byte* find_catches(const Module& module, const IndexEntry& index, const IndexEntry& next, const u32 function) noexcept {
    const Byte* const entries = module.table + index.catches;
    const u32 count = (next.catches - index.catches) / static_cast<u32>(sizeof(CatchEntry));
    const u32 after = first_after(entries, count, sizeof(CatchEntry), u32_max, 0, function);
    if (after == 0) return nullptr;
    const CatchEntry found = read_at<CatchEntry>(entries + (after - 1) * sizeof(CatchEntry));
    return found.function == function ? reinterpret_cast<const Byte*>(module.base + found.table) : nullptr;
}

uptr personality_of(const Module& module, const u32 encoding) noexcept {
    const u32 which = (encoding & UNWIND_PERSONALITY_MASK) >> 28;
    if (which == 0) return 0;
    const u32 list = read_at<u32>(module.table + 12);
    const u32 slot = read_at<u32>(module.table + list + static_cast<usize>(which - 1) * 4);
    const uptr result = read_at<uptr>(module.base + slot);
    return result;
}

} // namespace

bool find_frame(const Module& module, const uptr address, Frame& frame) noexcept {
    if (module.table == nullptr) return false;
    const u32 wanted = static_cast<u32>(address - module.base);
    const Byte* const indexes = module.table + read_at<u32>(module.table + 20);
    const u32 count = read_at<u32>(module.table + 24);
    if (count < 2) return false; // the last only ends the one before
    const u32 after = first_after(indexes, count - 1, sizeof(IndexEntry), u32_max, 0, wanted);
    if (after == 0) return false;
    const IndexEntry index = read_at<IndexEntry>(indexes + (after - 1) * sizeof(IndexEntry));
    const IndexEntry next = read_at<IndexEntry>(indexes + after * sizeof(IndexEntry));
    if (index.page == 0) return false;
    Located located{};
    if (!find_in_page(module.table, index, wanted, located)) return false;
    if (located.encoding == 0) return false; // the linker's mark for code with no entry
    frame = Frame{};
    frame.encoding = located.encoding;
    if ((located.encoding & UNWIND_ARM64_MODE_MASK) == UNWIND_ARM64_MODE_DWARF) {
        if (module.dwarf == nullptr) return false;
        return read_dwarf_frame(module.dwarf + (located.encoding & UNWIND_ARM64_DWARF_SECTION_OFFSET), address, frame);
    }
    frame.start = module.base + located.function;
    if ((located.encoding & UNWIND_HAS_LSDA) != 0 && reads_catch_table(personality_of(module, located.encoding))) {
        frame.catches = find_catches(module, index, next, located.function);
        if (frame.catches == nullptr) return false;
    }
    return true;
}

bool step_out(const Module& module, const Frame& frame, Context& context) noexcept {
    static_cast<void>(module);
    const u32 encoding = frame.encoding;
    const u32 mode = encoding & UNWIND_ARM64_MODE_MASK;
    if (mode == UNWIND_ARM64_MODE_DWARF) return step_dwarf_frame(frame, context);
    // The saved pairs lie downwards from the frame record, or from the
    // caller's stack pointer in a function without one.
    constexpr u32 frame_pointer = 29;
    constexpr u32 link = 30;
    const u32 stack_bytes = ((encoding & UNWIND_ARM64_FRAMELESS_STACK_SIZE_MASK) >> 12) * 16;
    const bool has_record = mode == UNWIND_ARM64_MODE_FRAME;
    if (!has_record && mode != UNWIND_ARM64_MODE_FRAMELESS) return false;
    const uptr caller_stack = has_record ? context.x[frame_pointer] + 16 : context.stack + stack_bytes;
    uptr saved = has_record ? context.x[frame_pointer] - 8 : caller_stack - 8;
    for (u32 pair = 0; pair < 5; ++pair) {
        if ((encoding & (UNWIND_ARM64_FRAME_X19_X20_PAIR << pair)) == 0) continue;
        context.x[19 + 2 * pair] = read_at<u64>(saved);
        context.x[20 + 2 * pair] = read_at<u64>(saved - 8);
        saved -= 16;
    }
    for (u32 pair = 0; pair < 4; ++pair) {
        if ((encoding & (UNWIND_ARM64_FRAME_D8_D9_PAIR << pair)) == 0) continue;
        context.d[2 * pair] = read_at<u64>(saved);
        context.d[2 * pair + 1] = read_at<u64>(saved - 8);
        saved -= 16;
    }
    if (has_record) {
        const uptr record = context.x[frame_pointer];
        context.x[frame_pointer] = read_at<u64>(record);
        context.x[link] = read_at<u64>(record + 8);
    }
    context.stack = caller_stack;
    context.x[link] = without_signature(context.x[link]);
    context.address = context.x[link];
    return true;
}

} // namespace stxlib::exceptions

#endif
