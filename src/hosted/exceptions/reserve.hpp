#pragma once

// The storage a throw uses when the heap has none: std::bad_alloc itself is
// thrown then. Blocks behind one bitmask; taking and giving back are each
// one atomic update, so a throw takes no lock.

#include "stxlib/types.hpp"

#include <atomic>
#include <bit>

namespace stxlib::exceptions {

class Reserve final {
public:
    static constexpr u32 block_count = 32;
    static constexpr usize block_bytes = 1024;

    constexpr Reserve() noexcept = default;
    Reserve(const Reserve&) = delete;
    Reserve& operator=(const Reserve&) = delete;

    // A block and its slot (1 to block_count), or null with slot 0 when the
    // request is too large or every block is taken.
    [[nodiscard]] void* take(const usize bytes, u32& slot) noexcept {
        slot = 0;
        if (bytes > block_bytes) return nullptr;
        u32 used = used_.load(std::memory_order_relaxed);
        while (used != u32_max) {
            const u32 index = static_cast<u32>(std::countr_one(used));
            const u32 mark = static_cast<u32>(1) << index;
            if (used_.compare_exchange_weak(used, used | mark, std::memory_order_acquire, std::memory_order_relaxed)) {
                slot = index + 1;
                void* const result = blocks_[index].bytes;
                return result;
            }
        }
        return nullptr;
    }

    void give_back(const u32 slot) noexcept {
        const u32 mark = static_cast<u32>(1) << (slot - 1);
        static_cast<void>(used_.fetch_and(~mark, std::memory_order_release));
    }

private:
    struct alignas(16) Block final {
        Byte bytes[block_bytes];
    };

    std::atomic<u32> used_{0};
    Block blocks_[block_count]{};
};

} // namespace stxlib::exceptions
