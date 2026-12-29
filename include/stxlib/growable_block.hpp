#pragma once

// One allocation that grows in place by a fixed chunk (owner, 2026-12-29:
// "we need a way to signal that we want the *same* allocation to be
// expanded by a fixed size chunk. the allocator keeps track of and provides
// such."). A canvas that grows when its boundary moves, a window's raster
// that follows its window: each is one block whose bytes stay where they
// are while it grows and shrinks, so no second copy ever exists beside it
// and nothing of the heap is fragmented by it.
//
// A GrowableBlock reserves address space for the most it may hold and
// commits it a chunk at a time, the chunk the caller sets (rows of a
// canvas, a band of a raster's rows). It is the allocator's: the same
// reservations and commits stx_minmallocpp's regions are made of (its
// os.hpp; the host backend's own, hosted/space_backend.hpp), counted
// against the fixed-region backend's one budget where a build has it,
// from that backend's growable area where the build gives one, and counted
// for the whole process by stxlib_state (growable_usage).
//
// Where the address space costs memory (Emscripten's linear memory, a
// fixed block's placements 0 and 1), a block is reserved for what it needs
// and grows its reservation: in place where it can (os.hpp, extend), and,
// for a block made with Moves::when_full, by moving once to a reservation
// twice as large where it cannot. Elsewhere a block is reserved for its
// largest size and never moves.
//
// The block's bytes: committed bytes read as zero the first time, and
// again after shrink_to gave their chunk back. The bytes of the last
// chunk kept by shrink_to stay as they were. data() is the same address
// for the block's life, except across a grow_to that moves a
// Moves::when_full block, which says so (moved).
//
// Concurrency: one owner, as for any object; a block is moved only as a
// handle, never copied.
//
// Failures (ErrorKind): invalid_argument for a chunk of 0 or a first size
// past the most; limit_exceeded when a size rounded to whole chunks would
// overflow, and when a Moves::never block is asked past its reservation;
// out_of_memory when the host or the fixed block refuses the reservation
// or a commit. A refused grow_to changes nothing: the block keeps what it
// had.

#include "stxlib/result.hpp"
#include "stxlib/types.hpp"

namespace stxlib {

class GrowableBlock final {
public:
    // Whether a block may move when its reservation is full and cannot
    // grow where it lies.
    enum class Moves : u8 {
        never = 0,
        when_full = 1,
    };

    // Reserves address space for `most` bytes and commits `first`; `chunk`
    // is rounded up to the commit unit (the host's page, at least 4 KiB),
    // and `most` and `first` to whole chunks. `most` 0 with `first` 0 is
    // the empty block, which holds nothing until it grows (a Moves::never
    // empty block cannot).
    [[nodiscard]] static OperationResult<GrowableBlock> reserve(usize most, usize chunk, usize first,
                                                                Moves moves = Moves::never) noexcept;

    GrowableBlock() noexcept = default;
    // Releases the reservation; borrows of its bytes end.
    ~GrowableBlock();
    GrowableBlock(const GrowableBlock&) = delete;
    GrowableBlock& operator=(const GrowableBlock&) = delete;
    GrowableBlock(GrowableBlock&& other) noexcept;
    // Releases this block's reservation first.
    GrowableBlock& operator=(GrowableBlock&& other) noexcept;

    // Commits whole chunks until at least `bytes` are committed; bytes at or
    // under committed() change nothing. Past reserved(): a Moves::when_full
    // block extends its reservation in place where it can, else moves to a
    // new one, its committed bytes copied (moved() then says so); a
    // Moves::never block refuses with limit_exceeded. Refused, the block is
    // unchanged.
    [[nodiscard]] OperationStatus grow_to(usize bytes) noexcept;
    // Gives back the whole chunks past `bytes` (rounded up to a chunk); the
    // reservation stays.
    void shrink_to(usize bytes) noexcept;

    // The block's first byte, null for the empty block. Borrowed from this
    // block: valid until it is moved from, destroyed or moved by grow_to.
    [[nodiscard]] Byte* data() const noexcept { return base_; }
    [[nodiscard]] usize committed() const noexcept { return committed_; }
    [[nodiscard]] usize reserved() const noexcept { return reserved_; }
    [[nodiscard]] usize chunk() const noexcept { return chunk_; }
    [[nodiscard]] Moves moves() const noexcept { return moves_; }
    // How many times grow_to has moved the block (always 0 for
    // Moves::never): a holder of data() compares it to know its borrow went
    // stale.
    [[nodiscard]] usize moved() const noexcept { return moved_; }

private:
    GrowableBlock(Byte* const base, const usize reserved, const usize chunk, const Moves moves) noexcept
        : base_(base), reserved_(reserved), chunk_(chunk), moves_(moves) {}

    void release() noexcept;
    [[nodiscard]] OperationStatus widen(usize bytes) noexcept;

    Byte* base_{nullptr};
    usize reserved_{0};
    usize committed_{0};
    usize chunk_{0};
    usize moved_{0};
    Moves moves_{Moves::never};
};

// What the process's growable blocks hold now: their count, their reserved
// address space and their committed bytes, counted by stxlib_state for every
// module.
struct GrowableUsage final {
    usize blocks{0};
    usize reserved_bytes{0};
    usize committed_bytes{0};
};

struct growable_usage_t final {
    [[nodiscard]] GrowableUsage operator()() const noexcept;
};
inline constexpr growable_usage_t growable_usage{};

} // namespace stxlib
