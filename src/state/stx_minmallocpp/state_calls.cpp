// stxlib_state's allocator (state.hpp, AllocatorCalls) over stx_minmallocpp.
// Compiled in place of src/state/allocator.cpp when STXLIB_ALLOCATOR is
// stx_minmallocpp (CMakeLists.txt).
//
// No tag header and no registry: stx_minmallocpp itself refuses a release
// of anything that is not the start of a live block of its own, without
// reading the address (allocator.hpp), in every build. So tags_checked is
// true whatever STXLIB_ALLOCATION_TAGS says, and the block's address is the
// backend's own.

#include "state/state.hpp"

#include "state/space_usage.hpp"
#include "state/stx_minmallocpp/allocator.hpp"
#include "state/stx_minmallocpp/heap.hpp"
#include "state/stx_minmallocpp/os.hpp"
#include "hosted/thread_exit_backend.hpp"

namespace stxlib::state {

namespace {

constexpr u8 backend_value = 3; // memory::Backend::stx_minmallocpp

// The two result types name the same two outcomes with the same values, so
// the conversion below is the value itself and the call can be the
// function's last step.
static_assert(static_cast<u8>(stx_minmallocpp::Release::released) == static_cast<u8>(ReleaseOutcome::released) &&
                  static_cast<u8>(stx_minmallocpp::Release::refused) == static_cast<u8>(ReleaseOutcome::refused),
              "stx_minmallocpp's release outcomes are stxlib_state's");

ReleaseOutcome release_block(void* const block) noexcept {
    const stx_minmallocpp::Release outcome = stx_minmallocpp::release(block);
    const ReleaseOutcome result = static_cast<ReleaseOutcome>(static_cast<u8>(outcome));
    return result;
}

static_assert(sizeof(stx_minmallocpp::SizedBlock) == sizeof(SizedBlock), "the two block-and-size pairs agree");

SizedBlock allocate_sized(const usize size, const usize alignment) noexcept {
    const stx_minmallocpp::SizedBlock given = stx_minmallocpp::allocate_at_least(size, alignment);
    const SizedBlock result{.address = given.address, .bytes = given.bytes};
    return result;
}

// The growable blocks' address space, over the allocator's own host layer
// (os.hpp): the same reservations and commits its regions are made of, so
// the fixed-region backend counts them against its one budget.
// The host's page, and never less than the fixed-region backend's 4 KiB
// granule, which its commits count in.
usize space_unit() noexcept {
    const usize page = stx_minmallocpp::os::page_bytes();
    const usize result = page > 4096 ? page : 4096;
    return result;
}

void* reserve_space(const usize bytes) noexcept {
    void* const result = stx_minmallocpp::os::reserve_growable(bytes);
    if (result != nullptr) space_usage::reserved(bytes);
    return result;
}

bool commit_space(void* const address, const usize bytes) noexcept {
    const bool result = stx_minmallocpp::os::commit(address, bytes);
    if (result) space_usage::committed(bytes);
    return result;
}

void decommit_space(void* const address, const usize bytes) noexcept {
    stx_minmallocpp::os::decommit(address, bytes);
    space_usage::decommitted(bytes);
}

bool extend_space(void* const address, const usize bytes, const usize more) noexcept {
    const bool result = stx_minmallocpp::os::extend(address, bytes, more);
    if (result) space_usage::extended(more);
    return result;
}

void release_space(void* const address, const usize bytes, const usize committed) noexcept {
    // A growable block's reservation is its own (GrowableBlock keeps it), so
    // the host layer finds it; a refusal would mean the block's state is
    // contradicted, and the reservation is then kept, which costs address
    // space and breaks nothing.
    static_cast<void>(stx_minmallocpp::os::release(address, bytes, space_unit()));
    space_usage::released(bytes, committed);
}

constinit const AllocatorCalls calls{
    // The same signature: the allocator's own function, with no step between.
    .allocate = stx_minmallocpp::allocate,
    .release = release_block,
    .allocate_at_least = allocate_sized,
    .resize_in_place = stx_minmallocpp::resize_in_place,
    .space_unit = space_unit,
    .reserve_space = reserve_space,
    .commit_space = commit_space,
    .decommit_space = decommit_space,
    .extend_space = extend_space,
    .release_space = release_space,
    .space_usage = space_usage::now,
    .backend = backend_value,
    .tags_checked = true,
};

} // namespace

const AllocatorCalls* allocator(const u32 expected_layout) noexcept {
    if (expected_layout != layout_key) return nullptr;
    const AllocatorCalls* const result = &calls;
    return result;
}

#if defined(STXLIB_STATE_PRIVATE)
namespace detail {

// The private module's end over stx_minmallocpp (thread_exit_backend.hpp):
// heap.cpp's release_module returns every mapping at once.
void release_allocator_module() noexcept { stx_minmallocpp::release_module(); }

} // namespace detail
#endif

} // namespace stxlib::state
