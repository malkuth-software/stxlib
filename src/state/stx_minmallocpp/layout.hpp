#pragma once

// stx_minmallocpp: the constants of its address-space layout and its size
// classes, with the arithmetic every other file relies on.
//
// stx_minmallocpp is STXlib's own allocator, inspired by and derived from
// mimalloc v3, with many features of its own (the owner, 2026-11-15; NOTICE
// says what it takes and what it adds). The design is in the seat's
// DESIGN.md (notes); this header states the numbers.
//
// Address space. Memory is reserved from the host in regions of 1 GiB,
// aligned to 1 GiB, and cut into slices of 64 KiB, every one of them data.
// A region's metadata is not in it: it is in the region's book (below;
// page.hpp gives the book's tables), a reservation of its own that is
// never given back, so that a region that falls wholly idle can be
// (region.hpp, "Retiring a region"). Data is committed in units of 1 MiB
// (16 slices). A directory with one cell per GiB of a 48-bit address space
// says which GiBs are ours and names each region's book.
//
// 32-bit addresses (wasm32, the one 32-bit target types.hpp admits). The
// whole address space is at most 4 GiB, and 2 GiB under Emscripten's
// default MAXIMUM_MEMORY, so 1 GiB regions would leave room for one region
// and no mapping. There a region is 16 MiB, aligned to 16 MiB: 256 slices,
// all of them data, with a book of 320 KiB (below). A reserved byte is a
// byte of linear memory, which never shrinks (os.hpp; the Emscripten layer
// takes it from the break), so the region is kept small: a region few
// blocks use costs 16 MiB, not 64 (measured 2026-12-26: a GUI.Forms page
// held about 80 MiB in 445 MiB of 64 MiB regions). Addresses at or above
// 2 GiB are never ours, and blocks above 14 MiB have mappings of their own.
// Everything else (slices, units, pages, classes) is the same at both
// widths.
//
// Pages. A page is a run of slices that holds blocks of one size: 1 slice
// for blocks up to 8 KiB, 8 slices up to 64 KiB, 64 slices up to 512 KiB,
// so a page holds between 8 and 4,096 blocks. A larger block has a page to
// itself; above 32 MiB (14 MiB with 32-bit addresses) it has a mapping to
// itself.
//
// Size classes. 56 of them: 16 * (i + 1) for i < 8 (16 to 128), then for
// each k from 7 to 18 the four sizes 2^(k-2) * {5, 6, 7, 8} (160 to
// 524,288). Every class size is a multiple of 16. Above 128 bytes a block
// is at most 25% larger than the request (just above a power of two);
// below, the 16-byte step decides (a request of 17 bytes gets 32).
//
// Alignment (DESIGN.md, section 5.2, with the proof): for a power of two A
// from 16 to 65,536 and a request n, the class of round_up(n, A) has a size
// that is a multiple of A. A page's first block is at its first slice's
// start, a multiple of 65,536, and block i is at i * class size, so every
// block of that class is A-aligned. Aligned allocation is therefore
// ordinary allocation of the rounded size; no block is ever handed out at
// an address inside another block.
//
// tests/stx_minmallocpp_tests.cpp checks class_of and class_bytes
// exhaustively over 1 to 524,288, the alignment claim over every (size,
// alignment) in range, and the block index (page.hpp) over every offset of
// every class.

#include "stxlib/types.hpp"

#include <bit>

namespace stxlib::stx_minmallocpp {

// ---- the address space ---------------------------------------------------------

// True where addresses are 64 bits wide; false on wasm32 (above).
inline constexpr bool wide_addresses = sizeof(uptr) == 8;
static_assert(sizeof(uptr) == 8 || sizeof(uptr) == 4, "stx_minmallocpp: addresses of 32 or 64 bits");

// `value` rounded up to a multiple of `alignment`, a power of two, for the
// constants below (round_up, further down, is the same for run-time values).
[[nodiscard]] consteval usize round_up_constant(const usize value, const usize alignment) {
    const usize result = (value + alignment - 1) & ~(alignment - 1);
    return result;
}

inline constexpr usize slice_shift = 16;
inline constexpr usize slice_bytes = static_cast<usize>(1) << slice_shift;
inline constexpr usize region_shift = wide_addresses ? 30 : 24;
inline constexpr usize region_bytes = static_cast<usize>(1) << region_shift;
inline constexpr usize region_slices = region_bytes / slice_bytes; // 16,384 (32-bit: 256)
inline constexpr usize unit_slices = 16;
inline constexpr usize unit_bytes = unit_slices * slice_bytes; // 1 MiB
inline constexpr usize region_units = region_slices / unit_slices; // 1,024 (32-bit: 16)

// Addresses at or above 2^address_bits are never ours (a reservation there
// is refused), so the directory has 2^18 cells (32-bit: 32). With 32-bit
// addresses the limit is 2^31, not 2^32: an address is shifted right by
// address_bits to test it, and a shift by the type's full width is
// undefined; 2 GiB is also Emscripten's default maximum memory.
inline constexpr usize address_bits = wide_addresses ? 48 : 31;
static_assert(address_bits < sizeof(uptr) * 8, "stx_minmallocpp: an address shifted by address_bits is defined");
inline constexpr usize directory_cells = static_cast<usize>(1) << (address_bits - region_shift);

// Regions alive at once: 1 TiB of them (32-bit: the directory's 128 cells
// bound it first).
inline constexpr usize region_capacity = 1024;

// ---- blocks and pages ----------------------------------------------------------

// Every block is aligned to at least this, and no block is smaller.
inline constexpr usize block_alignment = 16;

// A page's free blocks are bits in at most this many 64-bit words.
inline constexpr usize page_words = 64;
inline constexpr usize word_bits = 64;
inline constexpr usize page_blocks_limit = page_words * word_bits; // 4,096

inline constexpr usize class_count = 56;
inline constexpr usize linear_classes = 8;
inline constexpr usize largest_class_bytes = static_cast<usize>(1) << 19; // 512 KiB
// The largest block a size class serves. Where addresses are wide, every
// class. On wasm32 only the small and medium classes (up to 64 KiB, pages
// of 64 KiB and 512 KiB): a large class's page is 64 slices, 4 MiB, a
// quarter of a region, committed whole for the first block, so the twelve
// large classes (80 KiB to 512 KiB) held up to 48 MiB of a 64 MiB block
// for a few live blocks, and a refill needed a free run of 4 MiB in
// regions that had none. A larger block there is a page of one block,
// rounded to its slices (64 KiB).
inline constexpr usize class_served_limit = wide_addresses ? largest_class_bytes : static_cast<usize>(64) * 1024;

// PageMeta::class_index of a page that holds one block of its own size.
inline constexpr usize singleton_class = class_count;

// Slices per page, by the class's block size.
inline constexpr usize small_page_slices = 1;
inline constexpr usize medium_page_slices = 8;
inline constexpr usize large_page_slices = 64;
inline constexpr usize small_block_limit = slice_bytes / 8; // 8 KiB
inline constexpr usize medium_block_limit = slice_bytes; // 64 KiB

// Alignments up to a slice are met by the class rule above; larger ones, up
// to alignment_limit, by a page or mapping whose start is chosen aligned.
inline constexpr usize class_alignment_limit = slice_bytes;
inline constexpr usize alignment_limit = region_bytes;

// A block larger than this, or aligned to more than this, has a mapping to
// itself (region.hpp, huge mappings): 512 slices (32-bit: 64, so that the
// run a page of one block needs at the largest alignment, 2 * 64 - 1
// slices, fits a new 32-bit region's data; region.hpp checks it).
inline constexpr usize huge_threshold = static_cast<usize>(wide_addresses ? 32 : 4) * 1024 * 1024;

// On wasm32, where every reserved byte is linear memory and a mapping of
// its own starts on a region boundary (16 MiB apart), a block up to this
// size whose alignment is at most a slice is also a page of one block in a
// shared region: 224 slices, the largest run a new 32-bit region's data
// (240 slices) is sure to hold (region.hpp checks it). Where addresses are
// wide it is huge_threshold, and nothing changes.
inline constexpr usize singleton_limit = wide_addresses ? huge_threshold : static_cast<usize>(14) * 1024 * 1024;

// Whether a request is a page of one block rather than a mapping of its own.
[[nodiscard]] constexpr bool singleton_admits(const usize bytes, const usize alignment) noexcept {
    if constexpr (wide_addresses) return bytes <= huge_threshold && alignment <= huge_threshold;
    if (bytes <= huge_threshold && alignment <= huge_threshold) return true;
    return bytes <= singleton_limit && alignment <= slice_bytes;
}

// The largest request considered; anything above is refused before any
// arithmetic, so no rounding below can wrap.
inline constexpr usize largest_request = usize_max >> 1;

// ---- books ----------------------------------------------------------------------

// A region's book: its metadata, in a reservation of its own (page.hpp
// says what each table holds). One book per region slot (region.hpp),
// made when the slot first holds a region and kept for the program's life:
// a region added in the slot again, at whatever address, uses the same
// book. Byte offsets in the book, each table one entry per slice of the
// region:
//
//                   64-bit (slices)   32-bit (bytes)
//   page metas      0..15             0 (16 KiB)
//   header          16                16 KiB
//   slice heads     17                17 KiB
//   run lengths     18                18 KiB
//   run nexts       19                19 KiB
//   run previouses  20                20 KiB
//   free words      21..148           64 KiB (128 KiB)
//   remote words    149..276          192 KiB (128 KiB)
//   end             277 (17.3 MiB)    320 KiB
//
// The page metas come first and the book is aligned to their table's size
// (and to at least a slice), so a PageMeta's address, masked, is its
// book's (page.hpp, place_of). The small tables are aligned to a slice
// where addresses are wide (a host page may be that large) and to 1 KiB on
// wasm32, where the tables before the free words share one slice. The
// first book_eager_bytes are committed when a region is added; the free
// and remote words a unit at a time, as its data is (region.cpp).
inline constexpr usize page_meta_bytes = 64;
inline constexpr usize book_small_alignment = wide_addresses ? slice_bytes : 1024;
inline constexpr usize book_header_bytes = book_small_alignment;
inline constexpr usize book_metas_offset = 0;
inline constexpr usize book_metas_bytes = region_slices * page_meta_bytes;
inline constexpr usize book_header_offset = round_up_constant(book_metas_bytes, book_small_alignment);
inline constexpr usize book_heads_offset = book_header_offset + book_header_bytes;
inline constexpr usize book_lengths_offset = book_heads_offset + round_up_constant(region_slices * 4, book_small_alignment);
inline constexpr usize book_nexts_offset = book_lengths_offset + round_up_constant(region_slices * 2, book_small_alignment);
inline constexpr usize book_previouses_offset = book_nexts_offset + round_up_constant(region_slices * 4, book_small_alignment);
inline constexpr usize book_eager_bytes =
    round_up_constant(book_previouses_offset + round_up_constant(region_slices * 4, book_small_alignment), slice_bytes);
inline constexpr usize book_words_bytes = region_slices * page_words * 8;
inline constexpr usize book_free_offset = book_eager_bytes;
inline constexpr usize book_remote_offset = book_free_offset + book_words_bytes;
inline constexpr usize book_bytes = book_remote_offset + book_words_bytes;
inline constexpr usize book_alignment = book_metas_bytes > slice_bytes ? book_metas_bytes : slice_bytes;
// A book's room in the arena (below): its bytes rounded up to its alignment.
inline constexpr usize book_stride = round_up_constant(book_bytes, book_alignment);

static_assert(std::has_single_bit(book_alignment), "a book is aligned to a power of two");
static_assert(book_free_offset % slice_bytes == 0 && book_remote_offset % slice_bytes == 0 && book_bytes % slice_bytes == 0,
              "the free and remote words start and end on slices");
// The pinned layouts (the table above).
static_assert(!wide_addresses || (book_header_offset == 16 * slice_bytes && book_eager_bytes == 21 * slice_bytes &&
                                  book_remote_offset == 149 * slice_bytes && book_bytes == 277 * slice_bytes &&
                                  book_stride == 288 * slice_bytes),
              "the 64-bit book layout");
static_assert(wide_addresses || (book_header_offset == 16 * 1024 && book_eager_bytes == slice_bytes &&
                                 book_remote_offset == 3 * slice_bytes && book_bytes == 5 * slice_bytes &&
                                 book_stride == book_bytes),
              "the 32-bit book layout");

// The book arena. Where memory is fixed (os.hpp, fixed_memory_bytes: the
// one-thread web build's linear memory, the fixed block), the books come
// from one reservation made when the allocator starts, with a book for
// every region the memory can hold at once, so no book is an island among
// the regions and mappings, as a book reserved on its own would be there.
// Elsewhere (memory that can grow, or address space) the size is 0, there
// is no arena, and each book is reserved when its slot is first used.
[[nodiscard]] constexpr usize book_arena_books(const usize limit) noexcept {
    usize books = limit / region_bytes;
    if (books > region_capacity) books = region_capacity;
    if (books > directory_cells) books = directory_cells;
    const usize result = books == 0 ? 1 : books;
    return result;
}

[[nodiscard]] constexpr usize book_arena_bytes(const usize limit) noexcept {
    const usize result = limit == 0 ? 0 : book_arena_books(limit) * book_stride;
    return result;
}

// ---- size classes ---------------------------------------------------------------

// The block size of class `index`. Requires index < class_count.
[[nodiscard]] constexpr usize class_bytes(const usize index) noexcept {
    if (index < linear_classes) {
        const usize linear = block_alignment * (index + 1);
        return linear;
    }
    const usize step = index - linear_classes;
    const usize octave = 7 + (step >> 2);
    const usize quarters = 5 + (step & 3);
    const usize result = quarters << (octave - 2);
    return result;
}

// The smallest class whose blocks hold `bytes`. Requires
// 1 <= bytes <= largest_class_bytes.
[[nodiscard]] constexpr usize class_of(const usize bytes) noexcept {
    const usize last = bytes - 1;
    if (last < 128) {
        const usize linear = last >> 4;
        return linear;
    }
    // 2^octave <= last < 2^(octave + 1), octave from 7 to 18.
    const usize octave = static_cast<usize>(std::bit_width(last)) - 1;
    const usize quarter = (last >> (octave - 2)) & 3;
    const usize result = linear_classes + ((octave - 7) << 2) + quarter;
    return result;
}

// `value` rounded up to a multiple of `alignment`, a power of two. Requires
// value <= largest_request and alignment <= alignment_limit, so the sum
// cannot wrap.
[[nodiscard]] constexpr usize round_up(const usize value, const usize alignment) noexcept {
    const usize mask = alignment - 1;
    const usize result = (value + mask) & ~mask;
    return result;
}

// What a class's pages look like. Fixed per class, computed once, at
// compile time (the performance notes' principle 5: the shape is fixed
// before the loop).
struct ClassShape final {
    usize block_bytes{0};
    usize page_slices{0};
    // Blocks per page: floor(page bytes / block bytes), 8 to 4,096.
    usize capacity{0};
    // Bitmap words in use: ceil(capacity / 64).
    usize words{0};
    // ceil(2^42 / block_bytes): the block index of a byte offset in the
    // page is (offset * divide_magic) >> 42 (page.hpp, block_index).
    u64 divide_magic{0};
};

inline constexpr usize divide_shift = 42;

[[nodiscard]] constexpr ClassShape shape_of_class(const usize index) noexcept {
    const usize block = class_bytes(index);
    usize slices = large_page_slices;
    if (block <= small_block_limit) {
        slices = small_page_slices;
    } else if (block <= medium_block_limit) {
        slices = medium_page_slices;
    }
    const usize capacity = (slices * slice_bytes) / block;
    const u64 numerator = static_cast<u64>(1) << divide_shift;
    const u64 magic = (numerator + static_cast<u64>(block) - 1) / static_cast<u64>(block);
    const ClassShape result{
        .block_bytes = block,
        .page_slices = slices,
        .capacity = capacity,
        .words = (capacity + word_bits - 1) / word_bits,
        .divide_magic = magic,
    };
    return result;
}

struct ClassTable final {
    ClassShape shapes[class_count]{};
};

[[nodiscard]] constexpr ClassTable make_class_table() noexcept {
    ClassTable table{};
    for (usize index = 0; index < class_count; ++index) {
        table.shapes[index] = shape_of_class(index);
    }
    return table;
}

inline constexpr ClassTable class_table = make_class_table();

// The table's own invariants, checked for every class at compile time:
// sizes strictly increase in multiples of 16 up to the largest; a page
// holds 8 to 4,096 blocks; every class round-trips through class_of.
[[nodiscard]] constexpr bool class_table_holds() noexcept {
    usize previous = 0;
    for (usize index = 0; index < class_count; ++index) {
        const ClassShape& shape = class_table.shapes[index];
        if (shape.block_bytes <= previous) return false;
        if (shape.block_bytes % block_alignment != 0) return false;
        if (shape.capacity < 8 || shape.capacity > page_blocks_limit) return false;
        if (shape.words == 0 || shape.words > page_words) return false;
        if (class_of(shape.block_bytes) != index) return false;
        if (class_of(previous + 1) != index) return false;
        previous = shape.block_bytes;
    }
    const bool ends_at_largest = previous == largest_class_bytes;
    return ends_at_largest;
}

static_assert(class_table_holds(), "stx_minmallocpp: the size class table");
static_assert(class_bytes(0) == 16 && class_bytes(7) == 128 && class_bytes(8) == 160 && class_bytes(55) == largest_class_bytes,
              "stx_minmallocpp: the class sizes at the joins");

} // namespace stxlib::stx_minmallocpp
