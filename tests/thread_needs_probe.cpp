// The negative control of stxlib_thread_needs (tools/check_thread_needs.py):
// a test program that starts a thread without saying it needs one, as a
// phase added without tests/threads_available.hpp's skip would. It is built
// only on request; its registration names it without running it, and the
// check must find the way from main to the start.

#include "stxlib/threads.hpp"

#include "test_support.hpp"

namespace {

void entry(const stxlib::StopSignal&, void* const) noexcept {}

void starts_a_thread() {
    stxlib::OperationResult<stxlib::Thread> started = stxlib::Thread::start(entry, nullptr);
    CHECK(started.succeeded());
}

} // namespace

int main() {
    starts_a_thread();
    return stxlib_tests::finish("thread_needs_probe");
}
