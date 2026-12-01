#pragma once

// Shared by stx_hash's tests: the inverse of the mix (for keys with chosen
// hashes), and storage that counts its blocks and can be told to refuse.

#include "algorithms/stx_btree/page_allocator.hpp"
#include "algorithms/stx_hash/linear_table.hpp"
#include "core/checked.hpp"
#include "stxlib/memory.hpp"
#include "stxlib/types.hpp"

#include "../stx_btree/btree_test_support.hpp"

#include <cstddef>
#include <cstring>

namespace stx_hash_tests {

// The inverse of stx_hash::mix64.
[[nodiscard]] STXLIB_MODULAR inline stxlib::u64 unmix64(const stxlib::u64 hash) noexcept {
    stxlib::u64 word = hash;
    word = (word ^ (word >> 31) ^ (word >> 62)) * 0x319642b2d24d8ec3ULL;
    word = (word ^ (word >> 27) ^ (word >> 54)) * 0x96de1b173f119089ULL;
    word = word ^ (word >> 30) ^ (word >> 60);
    return word;
}

// While `limited`, `remaining` more allocations are allowed and the rest
// refused. `live` counts blocks out.
struct Budget final {
    bool limited = false;
    stxlib::usize remaining = 0;
    stxlib::usize live = 0;
    stxlib::usize refusals = 0;
};

class BudgetBlocks final {
public:
    explicit BudgetBlocks(Budget* const budget_source) noexcept : budget(budget_source) {}

    [[nodiscard]] void* allocate(const stxlib::usize bytes, const stxlib::usize alignment) const noexcept {
        if (!allowed()) return nullptr;
        void* const block = stxlib::memory::allocate(bytes, alignment);
        stx_btree_tests::TestFailure::expect(block != nullptr, "storage", "the test machine ran out of memory");
        (*budget).live += 1;
        return block;
    }
    void release(void* const block) const noexcept {
        stxlib::memory::release(block);
        stx_btree_tests::TestFailure::expect((*budget).live > 0, "storage", "a block given back was out");
        (*budget).live -= 1;
    }
    [[nodiscard]] void* allocate_page(stxlib::stx_btree::PageKind, const std::size_t bytes,
                                      const std::size_t alignment) const noexcept {
        void* const page = allocate(bytes, alignment);
        if (page != nullptr) std::memset(page, 0, bytes);
        return page;
    }
    void deallocate_page(stxlib::stx_btree::PageKind, void* const page, std::size_t, std::size_t) const noexcept {
        release(page);
    }
    [[nodiscard]] bool operator==(const BudgetBlocks& other) const noexcept { return budget == other.budget; }

private:
    [[nodiscard]] bool allowed() const noexcept {
        if (!(*budget).limited) return true;
        if ((*budget).remaining == 0) {
            (*budget).refusals += 1;
            return false;
        }
        (*budget).remaining -= 1;
        return true;
    }

    Budget* budget;
};

} // namespace stx_hash_tests
