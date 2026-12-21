// stxlib::audio's inventory policy (inventory.hpp).

#include "audio/inventory.hpp"

namespace stxlib::audio::detail {

void Inventory::configure(const u32 period, const u32 ceiling, const u32 rate) noexcept {
    period_ = period > 0 ? period : 1;
    rate_ = rate > 0 ? rate : 48000;
    const u32 five_ms = rate_ / 200;
    u32 floor_frames = 2 * period_;
    if (floor_frames < five_ms) floor_frames = five_ms;
    floor_ = floor_frames;
    ceiling_ = ceiling > floor_frames ? ceiling : floor_frames;
    calm_ = 0;
    stepping_ = false;
    level_.store(floor_, MemoryOrder::relaxed);
    raises_.store(0, MemoryOrder::relaxed);
    lowers_.store(0, MemoryOrder::relaxed);
}

void Inventory::underflow() noexcept {
    calm_ = 0;
    stepping_ = false;
    const u32 level = level_.load(MemoryOrder::relaxed);
    if (level >= ceiling_) return;
    const u32 doubled = level > ceiling_ / 2 ? ceiling_ : 2 * level;
    level_.store(doubled, MemoryOrder::relaxed);
    static_cast<void>(raises_.fetch_add(1, MemoryOrder::relaxed));
}

void Inventory::elapsed(const u32 frames) noexcept {
    const u32 level = level_.load(MemoryOrder::relaxed);
    if (level <= floor_) {
        calm_ = 0;
        stepping_ = false;
        return;
    }
    calm_ += frames;
    const u64 wait = static_cast<u64>(rate_) * (stepping_ ? step_seconds : calm_seconds);
    if (calm_ < wait) return;
    calm_ = 0;
    stepping_ = true;
    const u32 lowered = level - floor_ > period_ ? level - period_ : floor_;
    level_.store(lowered, MemoryOrder::relaxed);
    static_cast<void>(lowers_.fetch_add(1, MemoryOrder::relaxed));
}

} // namespace stxlib::audio::detail
