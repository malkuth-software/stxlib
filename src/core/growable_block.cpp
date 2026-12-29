// One allocation that grows in place by a fixed chunk
// (include/stxlib/growable_block.hpp), over stxlib_state's address-space
// calls (state.hpp, AllocatorCalls: reserve_space and the rest), which are
// the allocator's own host layer under stx_minmallocpp and the host's
// mapping calls under the host backend.
//
// The block's invariant: base_ is null exactly when reserved_ is 0;
// committed_ and reserved_ are whole chunks, committed_ <= reserved_; the
// first committed_ bytes are committed and the rest of the reservation is
// not. Every step below keeps it whole when it refuses.

#include "stxlib/growable_block.hpp"

#include "core/host_failure.hpp"
#include "core/managed_runtime.hpp"
#include "state/state.hpp"

#include <cstring>

namespace stxlib {

namespace {

// `value` rounded up to a multiple of `unit` (a power of two for the commit
// unit, any nonzero value for a chunk); 0 with `overflowed` set when it
// cannot be represented.
[[nodiscard]] usize rounded_up(const usize value, const usize unit, bool& overflowed) noexcept {
    const usize remainder = value % unit;
    if (remainder == 0) return value;
    const usize missing = unit - remainder;
    if (value > usize_max - missing) {
        overflowed = true;
        return 0;
    }
    const usize result = value + missing;
    return result;
}

[[nodiscard]] OperationStatus refused(const ErrorKind kind, const Operation operation) noexcept {
    const OperationStatus result = host_failure::failed(kind, operation, HostCode::none);
    return result;
}

} // namespace

OperationResult<GrowableBlock> GrowableBlock::reserve(const usize most, const usize chunk, const usize first,
                                                      const Moves moves) noexcept {
    const Operation reserve_operation = "stxlib.growable.reserve";
    if (chunk == 0 || first > most) {
        return OperationResult<GrowableBlock>::failure(
            host_failure::record(ErrorKind::invalid_argument, reserve_operation, HostCode::invalid_value));
    }
    const state::AllocatorCalls& calls = state::current_allocator();
    const usize unit = calls.space_unit();
    bool overflowed = false;
    const usize whole_chunk = rounded_up(chunk, unit, overflowed);
    const usize whole_most = overflowed ? 0 : rounded_up(most, whole_chunk, overflowed);
    const usize whole_first = overflowed ? 0 : rounded_up(first, whole_chunk, overflowed);
    if (overflowed) {
        return OperationResult<GrowableBlock>::failure(
            host_failure::record(ErrorKind::limit_exceeded, reserve_operation, HostCode::too_long));
    }
    if (whole_most == 0) return OperationResult<GrowableBlock>::success(GrowableBlock(nullptr, 0, whole_chunk, moves));
    // The reservation and its first commit are one critical step for a
    // managed thread, as an allocation is (memory.cpp).
    const managed::CriticalScope critical;
    void* const space = calls.reserve_space(whole_most);
    if (space == nullptr) {
        return OperationResult<GrowableBlock>::failure(
            host_failure::record(ErrorKind::out_of_memory, reserve_operation, HostCode::none));
    }
    GrowableBlock block(static_cast<Byte*>(space), whole_most, whole_chunk, moves);
    if (whole_first != 0) {
        if (!calls.commit_space(space, whole_first)) {
            return OperationResult<GrowableBlock>::failure(
                host_failure::record(ErrorKind::out_of_memory, reserve_operation, HostCode::none));
        }
        block.committed_ = whole_first;
    }
    return OperationResult<GrowableBlock>::success(static_cast<GrowableBlock&&>(block));
}

GrowableBlock::~GrowableBlock() { release(); }

GrowableBlock::GrowableBlock(GrowableBlock&& other) noexcept
    : base_(other.base_), reserved_(other.reserved_), committed_(other.committed_), chunk_(other.chunk_),
      moved_(other.moved_), moves_(other.moves_) {
    other.base_ = nullptr;
    other.reserved_ = 0;
    other.committed_ = 0;
    other.moved_ = 0;
}

GrowableBlock& GrowableBlock::operator=(GrowableBlock&& other) noexcept {
    if (this == &other) return *this;
    release();
    base_ = other.base_;
    reserved_ = other.reserved_;
    committed_ = other.committed_;
    chunk_ = other.chunk_;
    moved_ = other.moved_;
    moves_ = other.moves_;
    other.base_ = nullptr;
    other.reserved_ = 0;
    other.committed_ = 0;
    other.moved_ = 0;
    return *this;
}

OperationStatus GrowableBlock::grow_to(const usize bytes) noexcept {
    const Operation grow_operation = "stxlib.growable.grow";
    if (bytes <= committed_) return OperationStatus::success();
    if (chunk_ == 0) return refused(ErrorKind::invalid_argument, grow_operation); // a moved-from block
    bool overflowed = false;
    const usize target = rounded_up(bytes, chunk_, overflowed);
    if (overflowed) return refused(ErrorKind::limit_exceeded, grow_operation);
    if (target > reserved_) {
        const OperationStatus wider = widen(target);
        if (wider.failed()) return wider;
    }
    const state::AllocatorCalls& calls = state::current_allocator();
    const managed::CriticalScope critical;
    if (!calls.commit_space(base_ + committed_, target - committed_)) {
        return refused(ErrorKind::out_of_memory, grow_operation);
    }
    committed_ = target;
    return OperationStatus::success();
}

// Makes the reservation hold at least `target` bytes (whole chunks): in
// place where the host layer can extend it, else, for a Moves::when_full
// block, in a new reservation twice as large (or `target`, if larger), the
// committed bytes copied and the old reservation released. Refused, the
// block is unchanged.
OperationStatus GrowableBlock::widen(const usize target) noexcept {
    const Operation grow_operation = "stxlib.growable.grow";
    if (moves_ == Moves::never) return refused(ErrorKind::limit_exceeded, grow_operation);
    const state::AllocatorCalls& calls = state::current_allocator();
    const managed::CriticalScope critical;
    if (base_ != nullptr && calls.extend_space(base_, reserved_, target - reserved_)) {
        reserved_ = target;
        return OperationStatus::success();
    }
    // Twice the reservation, so that a block grown a chunk at a time moves
    // a logarithmic number of times; just the target when that is refused.
    usize wanted = target;
    if (reserved_ <= usize_max / 2 && reserved_ * 2 > wanted) wanted = reserved_ * 2;
    void* placed = calls.reserve_space(wanted);
    if (placed == nullptr && wanted != target) {
        wanted = target;
        placed = calls.reserve_space(wanted);
    }
    if (placed == nullptr) return refused(ErrorKind::out_of_memory, grow_operation);
    Byte* const moved_to = static_cast<Byte*>(placed);
    if (committed_ != 0) {
        if (!calls.commit_space(moved_to, committed_)) {
            calls.release_space(moved_to, wanted, 0);
            return refused(ErrorKind::out_of_memory, grow_operation);
        }
        std::memcpy(moved_to, base_, committed_);
    }
    if (base_ != nullptr) calls.release_space(base_, reserved_, committed_);
    base_ = moved_to;
    reserved_ = wanted;
    moved_ = moved_ + 1;
    return OperationStatus::success();
}

void GrowableBlock::shrink_to(const usize bytes) noexcept {
    if (bytes >= committed_ || chunk_ == 0) return;
    bool overflowed = false;
    const usize kept = rounded_up(bytes, chunk_, overflowed);
    if (overflowed || kept >= committed_) return;
    const state::AllocatorCalls& calls = state::current_allocator();
    const managed::CriticalScope critical;
    calls.decommit_space(base_ + kept, committed_ - kept);
    committed_ = kept;
}

void GrowableBlock::release() noexcept {
    if (base_ != nullptr) {
        const state::AllocatorCalls& calls = state::current_allocator();
        const managed::CriticalScope critical;
        calls.release_space(base_, reserved_, committed_);
    }
    base_ = nullptr;
    reserved_ = 0;
    committed_ = 0;
}

GrowableUsage growable_usage_t::operator()() const noexcept {
    const state::SpaceUsage usage = state::current_allocator().space_usage();
    const GrowableUsage result{.blocks = usage.blocks, .reserved_bytes = usage.reserved_bytes,
                               .committed_bytes = usage.committed_bytes};
    return result;
}

} // namespace stxlib
