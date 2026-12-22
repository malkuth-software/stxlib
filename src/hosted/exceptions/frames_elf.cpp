// Finding frames in ELF images: the linker's .eh_frame_hdr, a sorted table
// of .eh_frame's records (LSB Core 5.0, "Exception Frame Header"). The
// records themselves are dwarf_frames.cpp's.
//
// Which images are ours: the one holding this runtime (the linker names its
// header, __ehdr_start), whether a program or a library under a foreign
// program; and, where the program's images share one runtime
// (STXLIB_STATE_SHARED), the ones linked directly to that library. The
// loader is asked each time, so loading and unloading need no care.

#include "hosted/exceptions/itanium.hpp"
#include "hosted/exceptions/reading.hpp"

#if defined(STXLIB_OWN_EXCEPTIONS) && defined(__ELF__)

#include "stxlib/detail/early_exit.hpp"

#include <elf.h>
#include <link.h>

extern "C" const ElfW(Ehdr) __ehdr_start __attribute__((visibility("hidden")));

namespace stxlib::exceptions {

namespace {

// What an image's program headers say; `base` is what its addresses are
// relative to.
struct Image final {
    uptr base{0};
    const ElfW(Phdr)* headers{nullptr};
    usize count{0};
};

Image own_image() noexcept {
    const uptr start = reinterpret_cast<uptr>(&__ehdr_start);
    Image image{};
    image.headers = reinterpret_cast<const ElfW(Phdr)*>(start + __ehdr_start.e_phoff);
    image.count = __ehdr_start.e_phnum;
    for (usize index = 0; index < image.count; ++index) {
        const ElfW(Phdr)& part = image.headers[index];
        if (part.p_type == PT_LOAD && part.p_offset == 0) {
            image.base = start - part.p_vaddr;
            break;
        }
    }
    return image;
}

void describe(const Image& image, Module& module) noexcept {
    module = Module{};
    module.base = image.base;
    module.low = ~static_cast<uptr>(0);
    for (usize index = 0; index < image.count; ++index) {
        const ElfW(Phdr)& part = image.headers[index];
        const uptr start = image.base + part.p_vaddr;
        if (part.p_type == PT_GNU_EH_FRAME) {
            module.table = reinterpret_cast<const Byte*>(start);
            module.table_bytes = part.p_memsz;
        }
        if (part.p_type != PT_LOAD || (part.p_flags & PF_X) == 0) continue;
        if (start < module.low) module.low = start;
        if (start + part.p_memsz > module.high) module.high = start + part.p_memsz;
    }
}

struct Search final {
    uptr address;
    Image found{};
};

int holds_address(dl_phdr_info* const information, const size_t bytes, void* const context) {
    static_cast<void>(bytes);
    Search& search = *static_cast<Search*>(context);
    const Image image{(*information).dlpi_addr, (*information).dlpi_phdr, (*information).dlpi_phnum};
    for (usize index = 0; index < image.count; ++index) {
        const ElfW(Phdr)& part = image.headers[index];
        const uptr start = image.base + part.p_vaddr;
        if (part.p_type != PT_LOAD || search.address < start || search.address - start >= part.p_memsz) continue;
        search.found = image;
        return 1; // found: the loader's walk stops
    }
    return 0;
}

#if defined(STXLIB_STATE_SHARED)

// The parts of an image's dynamic section that name libraries.
struct Names final {
    const ElfW(Dyn)* entries{nullptr};
    const char* text{nullptr};
};

Names names_of(const Image& image) noexcept {
    Names names{};
    for (usize index = 0; index < image.count; ++index) {
        const ElfW(Phdr)& part = image.headers[index];
        if (part.p_type == PT_DYNAMIC) names.entries = reinterpret_cast<const ElfW(Dyn)*>(image.base + part.p_vaddr);
    }
    if (names.entries == nullptr) return names;
    for (const ElfW(Dyn)* entry = names.entries; (*entry).d_tag != DT_NULL; ++entry) {
        if ((*entry).d_tag != DT_STRTAB) continue;
        // glibc relocates this address in place; other loaders leave the offset.
        const uptr address = (*entry).d_un.d_ptr;
        names.text = reinterpret_cast<const char*>(address < image.base ? image.base + address : address);
    }
    return names;
}

// Whether `other` names this library among the ones it needs.
bool links_this_runtime(const Image& other) noexcept {
    const Names own = names_of(own_image());
    const Names theirs = names_of(other);
    if (own.text == nullptr || theirs.text == nullptr) return false;
    const char* own_name = nullptr;
    for (const ElfW(Dyn)* entry = own.entries; (*entry).d_tag != DT_NULL; ++entry) {
        if ((*entry).d_tag == DT_SONAME) own_name = own.text + (*entry).d_un.d_val;
    }
    if (own_name == nullptr) return false;
    for (const ElfW(Dyn)* entry = theirs.entries; (*entry).d_tag != DT_NULL; ++entry) {
        if ((*entry).d_tag == DT_NEEDED && __builtin_strcmp(theirs.text + (*entry).d_un.d_val, own_name) == 0) return true;
    }
    return false;
}

#endif

// Where the header's table starts, and what its values are relative to.
struct Index final {
    uptr base{0};
    const Byte* entries{nullptr};
    usize count{0};
};

bool read_index(const Module& module, Index& out) noexcept {
    if (module.table == nullptr) return false;
    constexpr u8 sorted_table = 0x3b; // signed 32-bit values relative to the header, the one form linkers write
    const Byte* cursor = module.table;
    const u8 version = take<u8>(cursor);
    const u8 frames_encoding = take<u8>(cursor);
    const u8 count_encoding = take<u8>(cursor);
    const u8 table_encoding = take<u8>(cursor);
    if (version != 1 || table_encoding != sorted_table) return false;
    out.base = reinterpret_cast<uptr>(module.table);
    uptr frames = 0;
    uptr count = 0;
    if (!take_pointer(cursor, frames_encoding, out.base, frames)) return false;
    if (!take_pointer(cursor, count_encoding, out.base, count)) return false;
    out.entries = cursor;
    out.count = count;
    return true;
}

} // namespace

bool reads_catch_table(const uptr personality) noexcept {
    return personality == reinterpret_cast<uptr>(&__gxx_personality_v0);
}

bool find_module(const uptr address, Module& module) noexcept {
    describe(own_image(), module);
    module.ours = true;
    if (address >= module.low && address < module.high) return true;
    Search search{address};
    STXLIB_EARLY_EXIT_NONE("the callback only reads, and the loader's walk does not unwind");
    if (dl_iterate_phdr(&holds_address, &search) == 0) return false;
    describe(search.found, module);
    module.ours = false;
#if defined(STXLIB_STATE_SHARED)
    module.ours = links_this_runtime(search.found);
#endif
    return true;
}

bool find_frame(const Module& module, const uptr address, Frame& frame) noexcept {
    Index index{};
    if (!read_index(module, index)) return false;
    constexpr usize entry_bytes = 8; // the function, then its record
    usize low = 0;
    usize high = index.count;
    while (low < high) {
        const usize middle = low + (high - low) / 2;
        if (moved(index.base, read_at<i32>(index.entries + middle * entry_bytes)) <= address) {
            low = middle + 1;
        } else {
            high = middle;
        }
    }
    if (low == 0) return false;
    const i32 record = read_at<i32>(index.entries + (low - 1) * entry_bytes + 4);
    frame = Frame{};
    return read_dwarf_frame(reinterpret_cast<const Byte*>(moved(index.base, record)), address, frame);
}

bool step_out(const Module& module, const Frame& frame, Context& context) noexcept {
    static_cast<void>(module);
    return step_dwarf_frame(frame, context);
}

} // namespace stxlib::exceptions

#endif
