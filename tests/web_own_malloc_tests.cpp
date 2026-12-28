// The web's one heap (src/hosted/emscripten/malloc_emscripten.cpp): every
// way a web program allocates lands in stx_minmallocpp. The class: a block
// from any allocation entry, C, C++ or Emscripten's runtime's, is a live
// block in the allocator's own records (usable_size, decided from its page
// and huge records without touching the address; allocator.hpp), and a
// large one is a reservation in its counts. The negative control: the same
// predicate refuses addresses that are no allocator block (static data, the
// stack, an address inside a block), so a block from any other heap would
// fail it. That no other heap is linked at all is checked on the link map
// (tests/web_own_malloc_link_tests.py, with dlmalloc's probe as its
// negative control).

#include "stxlib/web_memory.hpp"

#include "state/stx_minmallocpp/allocator.hpp"
#include "state/stx_minmallocpp/os.hpp"
#include "test_support.hpp"

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <emscripten/heap.h>
#include <malloc.h>
#include <memory>
#include <new>
#include <string>
#include <vector>

namespace {

using stxlib::usize;

[[nodiscard]] bool ours(const void* const block) { return stxlib::stx_minmallocpp::usable_size(block) != 0; }

struct alignas(256) Wide final {
    unsigned char bytes[256];
};

constinit unsigned char static_bytes[64]{};

void every_entry_is_ours() {
    void* const plain = std::malloc(100);
    CHECK(ours(plain));
    void* const zeroed = std::calloc(10, 10);
    CHECK(ours(zeroed));
    void* const grown = std::realloc(plain, 1 << 20);
    CHECK(ours(grown));
    void* const aligned = std::aligned_alloc(4096, 8192);
    CHECK(ours(aligned) && (reinterpret_cast<std::uintptr_t>(aligned) & 4095) == 0);
    void* posix = nullptr;
    CHECK(posix_memalign(&posix, 65536, 1000) == 0 && ours(posix));
    void* const old_style = memalign(512, 64);
    CHECK(ours(old_style));
    CHECK(malloc_usable_size(zeroed) >= 100);
    void* const builtin = emscripten_builtin_malloc(48);
    CHECK(ours(builtin));
    void* const builtin_aligned = emscripten_builtin_memalign(1024, 48);
    CHECK(ours(builtin_aligned));
    int* const one = new int(7);
    CHECK(ours(one));
    int* const many = new int[1000];
    CHECK(ours(many));
    Wide* const wide = new Wide{};
    CHECK(ours(wide) && (reinterpret_cast<std::uintptr_t>(wide) & 255) == 0);
    int* const quiet = new (std::nothrow) int(3);
    CHECK(ours(quiet));
    std::vector<int> numbers(1000, 1);
    CHECK(ours(numbers.data()));
    std::string text(200, 'x');
    CHECK(ours(text.data()));
    const std::unique_ptr<double[]> doubles = std::make_unique<double[]>(64);
    CHECK(ours(doubles.get()));

    // The negative control: the predicate refuses what is no block.
    unsigned char on_stack[64]{};
    CHECK(!ours(static_bytes));
    CHECK(!ours(on_stack));
    CHECK(!ours(static_cast<unsigned char*>(zeroed) + 16));
    CHECK(!ours(nullptr));

    delete quiet;
    delete wide;
    delete[] many;
    delete one;
    emscripten_builtin_free(builtin_aligned);
    emscripten_builtin_free(builtin);
    std::free(old_style);
    std::free(posix);
    std::free(aligned);
    std::free(grown);
    std::free(zeroed);
}

// A large malloc is a reservation of the allocator's, and the census sees
// it; realloc to zero frees and answers null; a failed request is null.
void large_blocks_are_reservations() {
#if !defined(STXLIB_MINMALLOCPP_FIXED_REGION)
    const stxlib::stx_minmallocpp::os::ReserveCounts before = stxlib::stx_minmallocpp::os::reserve_counts();
    void* const large = std::malloc(static_cast<usize>(20) << 20);
    CHECK(ours(large));
    const stxlib::stx_minmallocpp::os::ReserveCounts after = stxlib::stx_minmallocpp::os::reserve_counts();
    CHECK(after.reservations > before.reservations);
    const stxlib::WebMemoryUsage usage = stxlib::web_memory_usage();
    CHECK(usage.break_address > usage.heap_base);
    CHECK(usage.held_bytes >= (static_cast<usize>(20) << 20));
    CHECK(usage.linear_bytes >= usage.break_address);
    std::free(large);
#endif
    // C23 makes realloc(p, 0) undefined, so the compiler may fold a realloc
    // whose only use is a null test to "not null" and drop the call. The size
    // and the result go through volatiles, so the call reaches our realloc.
    void* const block = std::malloc(32);
    const volatile usize zero = 0;
    void* volatile shrunk = std::realloc(block, zero);
    CHECK(shrunk == nullptr);
    // Through a volatile size and pointer, so the compiler cannot fold the
    // unused allocation's null test away.
    const volatile usize too_large = SIZE_MAX / 2 + 1;
    void* volatile refused = std::malloc(too_large);
    CHECK(refused == nullptr);
    void* none = nullptr;
    CHECK(posix_memalign(&none, 3, 16) != 0 && none == nullptr);
}

} // namespace

int main() {
    every_entry_is_ours();
    large_blocks_are_reservations();
    return stxlib_tests::finish("web_own_malloc");
}
