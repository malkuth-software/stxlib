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

#include "state/stx_minmallocpp/allocator.hpp"
#include "state/stx_minmallocpp/heap.hpp"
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

constinit const AllocatorCalls calls{
    // The same signature: the allocator's own function, with no step between.
    .allocate = stx_minmallocpp::allocate,
    .release = release_block,
    .allocate_at_least = allocate_sized,
    .resize_in_place = stx_minmallocpp::resize_in_place,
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
