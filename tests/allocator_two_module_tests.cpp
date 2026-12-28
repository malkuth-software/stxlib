// Blocks of STXlib's allocator cross modules (include/stxlib/memory.hpp):
// this program and a shared library, each with its own copy of
// stxlib::boundary, allocate and release each other's blocks and owned
// objects through the one allocator in stxlib_state (layout 5). In
// tag-checking builds a block released by the wrong allocator, or one the
// allocator does not recognise, would end the process, so passing here
// means both copies reached the same allocator. Both copies also read one
// thread identity issuer. Tested, not proved (proofs/REPORT.md).

#include "allocator_two_module.hpp"

#include "test_support.hpp"

#include <cstdio>
#include <cstring>
#include <utility>

namespace {

using stxlib::usize;

bool filled(const void* const block, const usize size, const unsigned char fill) {
    const unsigned char* const bytes = static_cast<const unsigned char*>(block);
    bool result = true;
    for (usize index = 0; index < size; ++index) result = result && bytes[index] == fill;
    return result;
}

void same_allocator() {
    CHECK(stxlib_allocator_two_module::library_backend() == stxlib::memory::backend());
    CHECK(stxlib_allocator_two_module::library_tags_checked() == stxlib::memory::tags_checked());
}

void raw_blocks() {
    // Made in the library, released here; then the reverse. Sizes cross
    // stx_minmallocpp's classes (up to 512 KiB) and its singletons (3 MB).
    const usize sizes[] = {0, 1, 64, 1000, 70000, 3000000};
    for (const usize size : sizes) {
        void* const theirs = stxlib_allocator_two_module::library_allocate(size, 0xa5);
        CHECK(theirs != nullptr);
        if (theirs != nullptr) {
            CHECK(filled(theirs, size, 0xa5));
            stxlib::memory::release(theirs);
        }
        void* const ours = stxlib::memory::allocate(size, 64);
        CHECK(ours != nullptr);
        if (ours != nullptr) {
            std::memset(ours, 0x3c, size);
            stxlib_allocator_two_module::library_release(ours);
        }
    }
}

void owned_objects() {
    {
        // A Path made in the library, destroyed here.
        const stxlib::OperationResult<stxlib::Path> path =
            stxlib_allocator_two_module::library_path("/tmp/two/modules");
        CHECK(path.succeeded());
    }
    {
        // A Path made here, destroyed in the library.
        stxlib::OperationResult<stxlib::Path> path = stxlib::Path::parse("/tmp/one/module");
        CHECK(path.succeeded());
        stxlib_allocator_two_module::library_destroy_path(std::move(path));
    }
    {
        // A thread started in the library, joined and destroyed here.
        stxlib::u32 counter = 0;
        stxlib::OperationResult<stxlib::Thread> started = stxlib_allocator_two_module::library_thread(&counter);
        CHECK(started.succeeded());
        if (started.succeeded()) {
            stxlib::Thread thread = std::move(started).take_value();
            CHECK(thread.join() == stxlib::JoinResult::joined);
        }
        CHECK(counter == 1);
    }
    {
        // A pool created in the library, used and destroyed here.
        stxlib::OperationResult<stxlib::AtomicPool> created = stxlib_allocator_two_module::library_pool(2);
        CHECK(created.succeeded());
        if (created.succeeded()) {
            stxlib::AtomicPool pool = std::move(created).take_value();
            CHECK(pool.thread_count() == 2);
        }
    }
}

// The class: a process-wide service that a second copy of STXlib's code
// would duplicate. The allocator is one (above); so must be the thread
// identity issuer (1bd0c18b moved it into stxlib_state). gui_forms_tests'
// stxlib_state_sharing_tests checked this only downstream: two issuers
// would each count from 1 and hand two threads one identity, which
// breaks every owner check that compares identities (a Mutex's holder,
// the trace's thread numbers). Here both copies read the same identity on
// one thread, and threads first named by either copy, in turn, never
// share one. Negative control: two threads' identities differ as both
// copies read them, so the equality checks can fail.
constexpr int identity_threads = 8;

struct BothViews final {
    stxlib::u64 program{0};
    stxlib::u64 library{0};
};

void read_both(const stxlib::StopSignal&, void* const address) noexcept {
    BothViews& views = *static_cast<BothViews*>(address);
    views.program = stxlib::current_thread().value();
    views.library = stxlib_allocator_two_module::library_current_thread();
}

void one_identity_issuer() {
    const stxlib::u64 here = stxlib::current_thread().value();
    CHECK(here != 0);
    CHECK(stxlib_allocator_two_module::library_current_thread() == here);
    stxlib::u64 seen[identity_threads]{};
    BothViews views[identity_threads]{};
    for (int index = 0; index < identity_threads; ++index) {
        if (index % 2 == 0) {
            stxlib::OperationResult<stxlib::Thread> made =
                stxlib_allocator_two_module::library_identity_thread(&seen[index]);
            CHECK(made.succeeded());
            if (made.failed()) continue;
            stxlib::Thread thread = static_cast<stxlib::OperationResult<stxlib::Thread>&&>(made).take_value();
            CHECK(thread.join() == stxlib::JoinResult::joined);
        } else {
            stxlib::OperationResult<stxlib::Thread> made = stxlib::Thread::start(&read_both, &views[index]);
            CHECK(made.succeeded());
            if (made.failed()) continue;
            stxlib::Thread thread = static_cast<stxlib::OperationResult<stxlib::Thread>&&>(made).take_value();
            CHECK(thread.join() == stxlib::JoinResult::joined);
            CHECK(views[index].program == views[index].library);
            seen[index] = views[index].program;
        }
    }
    for (int index = 0; index < identity_threads; ++index) {
        CHECK(seen[index] != 0);
        CHECK(seen[index] != here);
        for (int other = 0; other < index; ++other) CHECK(seen[index] != seen[other]);
    }
    // The control: another thread's identity, read by both copies, is not
    // this thread's.
    CHECK(views[1].library != stxlib_allocator_two_module::library_current_thread());
}

// The class, again: the SIMD selection (simd.hpp: "the level every
// library uses for the rest of the process ... fixed at the first call, in
// any module"; ProcessState::simd_selection and simd_path_selection). Two
// selections would let two modules' kernels take different paths, and
// their results could differ in the last bit, which the bit-identity rule
// forbids. Before anything selects (this case runs first), the library's
// copy asks for the scalar level and the intrinsics path; the program's
// copy then selects and must see both, the library's copy reads the same,
// and neither copy may change them after. Negative control: on a machine
// whose hardware level is above scalar, a second selection would have
// taken the hardware level, so the level check tells one state from two;
// the path check tells them apart everywhere when the default is not
// intrinsics. Each is reported when it cannot tell.
void one_simd_selection() {
    namespace simd = stxlib::simd;
    CHECK(stxlib_allocator_two_module::library_request_level(simd::Level::scalar));
    CHECK(stxlib_allocator_two_module::library_request_path(simd::Path::intrinsics));
    CHECK(simd::selected_level() == simd::Level::scalar);
    CHECK(simd::selected_path() == simd::Path::intrinsics);
    CHECK(stxlib_allocator_two_module::library_selected_level() == simd::selected_level());
    CHECK(stxlib_allocator_two_module::library_selected_path() == simd::selected_path());
    CHECK(!simd::request_level(simd::Level::scalar));
    CHECK(!stxlib_allocator_two_module::library_request_level(simd::Level::scalar));
    CHECK(!simd::request_path(simd::Path::autovectorized));
    CHECK(!stxlib_allocator_two_module::library_request_path(simd::Path::autovectorized));
    if (simd::hardware_level() == simd::Level::scalar) {
        std::printf("allocator_two_module: the hardware level is scalar, so the level check cannot tell\n");
    }
}

} // namespace

int main() {
    // First: nothing may select the SIMD level or path before it.
    one_simd_selection();
    same_allocator();
    raw_blocks();
    owned_objects();
    one_identity_issuer();
    return stxlib_tests::finish("allocator_two_module");
}
