// StdAllocator (include/stxlib/std_allocator.hpp): a standard container
// that names it takes every block from STXlib's allocator. The class it
// hunts: storage of an internal standard container that leaks to the
// program's operator new. This program counts its own global operator new
// (a test program may replace it; a library never does) and every
// container below must leave the count at zero while it grows, rebinds
// (node containers allocate nodes, not values) and holds over-aligned
// values. Under stx_minmallocpp, where the container exposes its block's
// start, the block must also be one STXlib's allocator recognises
// (resize_in_place answers 0 for a block from elsewhere; the host backend
// never resizes in place, so the check is left out there).

#include "stxlib/memory.hpp"
#include "stxlib/std_allocator.hpp"
#include "test_support.hpp"

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <list>
#include <map>
#include <new>
#include <string>
#include <utility>
#include <vector>

namespace {

// The program's global operator new, counted while armed. Single-threaded.
bool counting = false;
std::uint64_t global_news = 0;

void* counted_new(const std::size_t size) {
    if (counting) ++global_news;
    void* const block = std::malloc(size == 0 ? 1 : size);
    if (block == nullptr) {
#if defined(__cpp_exceptions)
        throw std::bad_alloc();
#else
        std::abort();
#endif
    }
    return block;
}

} // namespace

void* operator new(const std::size_t size) {
    void* const block = counted_new(size);
    return block;
}
void* operator new[](const std::size_t size) {
    void* const block = counted_new(size);
    return block;
}
void operator delete(void* const block) noexcept {
    std::free(block);
}
void operator delete[](void* const block) noexcept {
    std::free(block);
}
void operator delete(void* const block, std::size_t) noexcept {
    std::free(block);
}
void operator delete[](void* const block, std::size_t) noexcept {
    std::free(block);
}

namespace {

using stxlib::StdAllocator;
using stxlib::usize;

// True when `address` is a live block of STXlib's allocator: growing it in
// place to its own size is always possible for our blocks, and 0 for others.
bool ours(const void* const address, const usize bytes) {
#if defined(STXLIB_EXPECT_STX_MINMALLOCPP)
    // resize_in_place to the block's own size: always possible for ours.
    const usize kept = stxlib::memory::resize_in_place(const_cast<void*>(address), bytes == 0 ? 1 : bytes);
    return kept != 0;
#else
    static_cast<void>(address);
    static_cast<void>(bytes);
    return true;
#endif
}

void vectors_take_our_blocks() {
    std::vector<std::uint32_t, StdAllocator<std::uint32_t>> values{};
    for (std::uint32_t index = 0; index < 1000; ++index) values.push_back(index);
    CHECK(values.size() == 1000);
    CHECK(ours(values.data(), values.capacity() * sizeof(std::uint32_t)));
    values.shrink_to_fit();
    CHECK(ours(values.data(), values.size() * sizeof(std::uint32_t)));
}

void strings_take_our_blocks() {
    using Text = std::basic_string<char, std::char_traits<char>, StdAllocator<char>>;
    Text text(200, 'x');
    text.append(300, 'y');
    CHECK(text.size() == 500 && text[0] == 'x' && text[499] == 'y');
    CHECK(ours(text.data(), text.capacity() + 1));
}

void nodes_take_our_blocks() {
    std::list<int, StdAllocator<int>> items{};
    for (int index = 0; index < 64; ++index) items.push_back(index);
    CHECK(items.size() == 64 && items.back() == 63);
    std::map<int, int, std::less<int>, StdAllocator<std::pair<const int, int>>> table{};
    for (int index = 0; index < 64; ++index) table.emplace(index, index * 2);
    CHECK(table.size() == 64 && table.at(10) == 20);
}

struct alignas(64) Wide {
    std::uint8_t bytes[64];
};

void over_aligned_values_keep_alignment() {
    std::vector<Wide, StdAllocator<Wide>> values(9);
    const std::uintptr_t address = reinterpret_cast<std::uintptr_t>(values.data());
    CHECK(address % 64 == 0);
    CHECK(ours(values.data(), values.size() * sizeof(Wide)));
}

void instances_compare_equal() {
    const StdAllocator<int> left{};
    const StdAllocator<double> right{};
    CHECK(left == right);
    CHECK(!(left != right));
    const StdAllocator<double> rebound(left);
    CHECK(rebound == right);
}

} // namespace

// The control: a container with std::allocator does reach the counted
// operator new, so a zero count above means something.
void the_counter_sees_std_allocator() {
    const std::uint64_t before = global_news;
    std::vector<int> values(100, 1);
    CHECK(values.size() == 100 && global_news > before);
}

int main() {
    counting = true;
    vectors_take_our_blocks();
    strings_take_our_blocks();
    nodes_take_our_blocks();
    over_aligned_values_keep_alignment();
    instances_compare_equal();
    CHECK(global_news == 0);
    the_counter_sees_std_allocator();
    counting = false;
    const int status = stxlib_tests::finish("stxlib std allocator");
    return status;
}
