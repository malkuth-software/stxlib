// Tests of growable blocks (include/stxlib/growable_block.hpp): one
// allocation that grows and shrinks in place by the caller's chunk. Each
// case hunts a class of fault, and each carries a negative control that
// shows its detector fires:
//   G1  the address never moves while a Moves::never block grows and
//       shrinks inside its reservation;
//   G2  bytes committed for the first time, or again after shrink_to gave
//       their chunk back, read zero (control: the last chunk shrink_to
//       keeps holds what was written, so the zero check reads real bytes);
//   G3  a refused grow_to changes nothing (control: the same grow inside
//       the reservation succeeds);
//   G4  sizes are whole chunks, and chunks whole commit units;
//   G5  growable_usage counts every reservation, commit, decommit and
//       release, and returns to where it began (control: a live block shows
//       in it);
//   G6  a move hands the reservation over whole, and an assignment releases
//       the reservation it replaces;
//   G7  a Moves::when_full block grows past its reservation with its bytes
//       kept, in place or moved, and says when it moved;
//   G8  bad arguments are refused as invalid_argument.

#include "stxlib/growable_block.hpp"

#include "test_support.hpp"

namespace {

using stxlib::Byte;
using stxlib::ErrorKind;
using stxlib::GrowableBlock;
using stxlib::GrowableUsage;
using stxlib::OperationResult;
using stxlib::OperationStatus;
using stxlib::usize;

constexpr usize kib = 1024;
constexpr usize mib = 1024 * kib;

[[nodiscard]] ErrorKind kind_of(const OperationStatus& status) {
    const ErrorKind kind = status.failed() ? (*status.error()).kind() : ErrorKind::internal_failure;
    return kind;
}

[[nodiscard]] ErrorKind kind_of(const OperationResult<GrowableBlock>& result) {
    const ErrorKind kind = result.failed() ? (*result.error()).kind() : ErrorKind::internal_failure;
    return kind;
}

[[nodiscard]] GrowableBlock made(const usize most, const usize chunk, const usize first,
                                 const GrowableBlock::Moves moves = GrowableBlock::Moves::never) {
    OperationResult<GrowableBlock> reserved = GrowableBlock::reserve(most, chunk, first, moves);
    CHECK(reserved.succeeded());
    if (reserved.failed()) return GrowableBlock();
    GrowableBlock block = static_cast<OperationResult<GrowableBlock>&&>(reserved).take_value();
    return block;
}

[[nodiscard]] bool all_zero(const Byte* const bytes, const usize count) {
    bool zero = true;
    for (usize index = 0; index < count; ++index) zero = zero && bytes[index] == 0;
    return zero;
}

void fill(Byte* const bytes, const usize count, const Byte value) {
    for (usize index = 0; index < count; ++index) bytes[index] = value;
}

void address_never_moves() {
    // G1
    GrowableBlock block = made(8 * mib, 256 * kib, 256 * kib);
    Byte* const first = block.data();
    CHECK(first != nullptr);
    for (usize size = 256 * kib; size <= 8 * mib; size += 256 * kib) {
        CHECK(block.grow_to(size).succeeded());
        CHECK(block.data() == first);
        if (block.committed() < size) break;
        block.data()[size - 1] = 1; // the whole committed range is writable
    }
    block.shrink_to(kib);
    CHECK(block.data() == first);
    CHECK(block.grow_to(8 * mib).succeeded());
    CHECK(block.data() == first);
    CHECK(block.moved() == 0);
}

void fresh_bytes_read_zero() {
    // G2
    const usize chunk = 64 * kib;
    GrowableBlock block = made(4 * mib, chunk, chunk);
    CHECK(all_zero(block.data(), block.committed()));
    CHECK(block.grow_to(4 * mib).succeeded());
    CHECK(all_zero(block.data(), block.committed()));
    fill(block.data(), block.committed(), 0x5a);
    block.shrink_to(chunk + 1); // keeps two chunks
    CHECK(block.committed() == 2 * chunk);
    // Control: the kept chunks hold what was written.
    CHECK(block.data()[0] == 0x5a && block.data()[2 * chunk - 1] == 0x5a);
    CHECK(!all_zero(block.data(), 2 * chunk));
    CHECK(block.grow_to(4 * mib).succeeded());
    CHECK(all_zero(block.data() + 2 * chunk, 4 * mib - 2 * chunk));
}

void refused_growth_changes_nothing() {
    // G3
    GrowableBlock block = made(mib, 64 * kib, 128 * kib);
    fill(block.data(), block.committed(), 0x33);
    Byte* const before_data = block.data();
    const usize before_committed = block.committed();
    const usize before_reserved = block.reserved();
    const OperationStatus past = block.grow_to(2 * mib);
    CHECK(past.failed());
    CHECK(kind_of(past) == ErrorKind::limit_exceeded);
    CHECK(block.data() == before_data);
    CHECK(block.committed() == before_committed);
    CHECK(block.reserved() == before_reserved);
    CHECK(block.data()[before_committed - 1] == 0x33);
    // Control: inside the reservation the same block grows.
    CHECK(block.grow_to(mib).succeeded());
    CHECK(block.committed() == mib);
}

void sizes_are_whole_chunks() {
    // G4
    GrowableBlock block = made(mib + 1, 3 * kib, 1);
    const usize chunk = block.chunk();
    CHECK(chunk >= 4 * kib && chunk % (4 * kib) == 0);
    CHECK(block.reserved() % chunk == 0 && block.reserved() >= mib + 1);
    CHECK(block.committed() == chunk);
    CHECK(block.grow_to(chunk + 1).succeeded());
    CHECK(block.committed() == 2 * chunk);
    block.shrink_to(1);
    CHECK(block.committed() == chunk);
    block.shrink_to(0);
    CHECK(block.committed() == 0);
}

void usage_is_counted() {
    // G5
    const GrowableUsage start = stxlib::growable_usage();
    {
        GrowableBlock block = made(2 * mib, 64 * kib, 64 * kib);
        const GrowableUsage live = stxlib::growable_usage();
        // Control: the live block shows.
        CHECK(live.blocks == start.blocks + 1);
        CHECK(live.reserved_bytes == start.reserved_bytes + block.reserved());
        CHECK(live.committed_bytes == start.committed_bytes + block.committed());
        CHECK(block.grow_to(mib).succeeded());
        CHECK(stxlib::growable_usage().committed_bytes == start.committed_bytes + mib);
        block.shrink_to(128 * kib);
        CHECK(stxlib::growable_usage().committed_bytes == start.committed_bytes + 128 * kib);
    }
    const GrowableUsage end = stxlib::growable_usage();
    CHECK(end.blocks == start.blocks);
    CHECK(end.reserved_bytes == start.reserved_bytes);
    CHECK(end.committed_bytes == start.committed_bytes);
}

void moves_hand_over_whole() {
    // G6
    const GrowableUsage start = stxlib::growable_usage();
    GrowableBlock first = made(mib, 64 * kib, 64 * kib);
    first.data()[0] = 7;
    Byte* const address = first.data();
    GrowableBlock second(static_cast<GrowableBlock&&>(first));
    CHECK(second.data() == address && second.data()[0] == 7);
    CHECK(first.data() == nullptr && first.reserved() == 0 && first.committed() == 0);
    CHECK(first.grow_to(1).failed()); // a moved-from block holds nothing
    GrowableBlock third = made(mib, 64 * kib, 64 * kib);
    CHECK(stxlib::growable_usage().blocks == start.blocks + 2);
    third = static_cast<GrowableBlock&&>(second);
    CHECK(third.data() == address && third.data()[0] == 7);
    CHECK(stxlib::growable_usage().blocks == start.blocks + 1);
}

void when_full_grows_past_its_reservation() {
    // G7
    const usize chunk = 64 * kib;
    GrowableBlock block = made(4 * chunk, chunk, 4 * chunk, GrowableBlock::Moves::when_full);
    for (usize index = 0; index < block.committed(); ++index) block.data()[index] = static_cast<Byte>(index % 251);
    const usize kept = block.committed();
    const usize before_moved = block.moved();
    Byte* const before = block.data();
    CHECK(block.grow_to(64 * chunk).succeeded());
    CHECK(block.committed() == 64 * chunk && block.reserved() >= 64 * chunk);
    bool same = true;
    for (usize index = 0; index < kept; ++index) same = same && block.data()[index] == static_cast<Byte>(index % 251);
    CHECK(same);
    CHECK(all_zero(block.data() + kept, block.committed() - kept));
    // Moved exactly when the address changed.
    CHECK((block.data() != before) == (block.moved() != before_moved));
    // The empty block of this kind grows from nothing.
    GrowableBlock empty = made(0, chunk, 0, GrowableBlock::Moves::when_full);
    CHECK(empty.data() == nullptr);
    CHECK(empty.grow_to(chunk).succeeded());
    CHECK(empty.data() != nullptr && empty.committed() == chunk);
    // Control: the never kind refuses the same growth.
    GrowableBlock never = made(0, chunk, 0);
    CHECK(kind_of(never.grow_to(chunk)) == ErrorKind::limit_exceeded);
}

void bad_arguments_are_refused() {
    // G8
    CHECK(kind_of(GrowableBlock::reserve(mib, 0, 0)) == ErrorKind::invalid_argument);
    CHECK(kind_of(GrowableBlock::reserve(mib, 64 * kib, 2 * mib)) == ErrorKind::invalid_argument);
    CHECK(kind_of(GrowableBlock::reserve(stxlib::usize_max, 64 * kib, 0)) == ErrorKind::limit_exceeded);
    // Control: the same sizes, in order, are accepted.
    CHECK(GrowableBlock::reserve(2 * mib, 64 * kib, mib).succeeded());
}

} // namespace

int main() {
    address_never_moves();
    fresh_bytes_read_zero();
    refused_growth_changes_nothing();
    sizes_are_whole_chunks();
    usage_is_counted();
    moves_hand_over_whole();
    when_full_grows_past_its_reservation();
    bad_arguments_are_refused();
    return stxlib_tests::finish("stxlib growable block");
}
