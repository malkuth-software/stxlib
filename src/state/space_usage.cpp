// The growable blocks' count (space_usage.hpp).

#include "state/space_usage.hpp"

#include <atomic>
#include <type_traits>

namespace stxlib::state::space_usage {

namespace {

constinit std::atomic<usize> blocks{0};
constinit std::atomic<usize> reserved_bytes{0};
constinit std::atomic<usize> committed_bytes{0};

static_assert(std::is_trivially_destructible_v<std::atomic<usize>>, "rule 2: the counts have no destructor to run at exit");

} // namespace

void reserved(const usize bytes) noexcept {
    blocks.fetch_add(1, std::memory_order_relaxed);
    reserved_bytes.fetch_add(bytes, std::memory_order_relaxed);
}

void extended(const usize bytes) noexcept { reserved_bytes.fetch_add(bytes, std::memory_order_relaxed); }

void committed(const usize bytes) noexcept { committed_bytes.fetch_add(bytes, std::memory_order_relaxed); }

void decommitted(const usize bytes) noexcept { committed_bytes.fetch_sub(bytes, std::memory_order_relaxed); }

void released(const usize bytes, const usize committed_bytes_left) noexcept {
    blocks.fetch_sub(1, std::memory_order_relaxed);
    reserved_bytes.fetch_sub(bytes, std::memory_order_relaxed);
    committed_bytes.fetch_sub(committed_bytes_left, std::memory_order_relaxed);
}

SpaceUsage now() noexcept {
    const SpaceUsage result{.blocks = blocks.load(std::memory_order_relaxed),
                            .reserved_bytes = reserved_bytes.load(std::memory_order_relaxed),
                            .committed_bytes = committed_bytes.load(std::memory_order_relaxed)};
    return result;
}

} // namespace stxlib::state::space_usage
