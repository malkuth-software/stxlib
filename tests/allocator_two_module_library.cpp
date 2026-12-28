// The library side of tests/allocator_two_module_tests.cpp (tests/allocator_two_module.hpp).

#include "allocator_two_module.hpp"

#include <cstring>
#include <utility>

namespace stxlib_allocator_two_module {

namespace {

void add_one(const stxlib::StopSignal&, void* const address) noexcept {
    stxlib::u32& counter = *static_cast<stxlib::u32*>(address);
    counter = counter + 1;
}

void write_identity(const stxlib::StopSignal&, void* const address) noexcept {
    *static_cast<stxlib::u64*>(address) = stxlib::current_thread().value();
}

} // namespace

void* library_allocate(const stxlib::usize size, const unsigned char fill) noexcept {
    void* const block = stxlib::memory::allocate(size, 16);
    if (block != nullptr) std::memset(block, fill, size);
    return block;
}

void library_release(void* const block) noexcept { stxlib::memory::release(block); }

stxlib::memory::Backend library_backend() noexcept { return stxlib::memory::backend(); }

bool library_tags_checked() noexcept { return stxlib::memory::tags_checked(); }

stxlib::OperationResult<stxlib::Path> library_path(const stxlib::TextView text) noexcept {
    stxlib::OperationResult<stxlib::Path> result = stxlib::Path::parse(text);
    return result;
}

stxlib::OperationResult<stxlib::Thread> library_thread(stxlib::u32* const counter) noexcept {
    stxlib::OperationResult<stxlib::Thread> result = stxlib::Thread::start(add_one, counter);
    return result;
}

stxlib::u64 library_current_thread() noexcept { return stxlib::current_thread().value(); }

stxlib::OperationResult<stxlib::Thread> library_identity_thread(stxlib::u64* const seen) noexcept {
    stxlib::OperationResult<stxlib::Thread> result = stxlib::Thread::start(write_identity, seen);
    return result;
}

bool library_request_level(const stxlib::simd::Level level) noexcept { return stxlib::simd::request_level(level); }

bool library_request_path(const stxlib::simd::Path path) noexcept { return stxlib::simd::request_path(path); }

stxlib::simd::Level library_selected_level() noexcept { return stxlib::simd::selected_level(); }

stxlib::simd::Path library_selected_path() noexcept { return stxlib::simd::selected_path(); }

stxlib::OperationResult<stxlib::AtomicPool> library_pool(const stxlib::u32 thread_count) noexcept {
    stxlib::OperationResult<stxlib::AtomicPool> result = stxlib::AtomicPool::create(thread_count);
    return result;
}

void library_destroy_path(stxlib::OperationResult<stxlib::Path>&& path) noexcept {
    const stxlib::OperationResult<stxlib::Path> destroyed = std::move(path);
    static_cast<void>(destroyed);
}

} // namespace stxlib_allocator_two_module
