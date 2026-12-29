// The negative control of stxlib_thread_needs (tools/check_thread_needs.py):
// a test program that needs threads without saying so, in each form the
// check must catch, as phases added without tests/threads_available.hpp's
// skip would. It is built only on request; its registration names it
// without running it, and the check must find the way from main to each
// form marked "expected" below.

#include "stxlib/clocks.hpp"
#include "stxlib/threads.hpp"
#include "stxlib/wake.hpp"

#include "test_support.hpp"

namespace {

void entry(const stxlib::StopSignal&, void* const) noexcept {}

// A thread started directly.
void starts_a_thread() {
    // thread-needs: expected thread
    stxlib::OperationResult<stxlib::Thread> started = stxlib::Thread::start(entry, nullptr);
    CHECK(started.succeeded());
}

// A library call given a timeout, reached through a helper: it waits on the
// host's futex inside the library, as BlockingStream::write does.
constexpr stxlib::Duration quiet_limit = stxlib::Duration::milliseconds(30);

void wait_quietly(stxlib::WakeChannel& channel) {
    // thread-needs: expected timed-call
    static_cast<void>(channel.wait(stxlib::View<stxlib::i64>(), quiet_limit));
}

void waits_with_a_timeout() {
    stxlib::OperationResult<stxlib::WakeChannel> made = stxlib::WakeChannel::create();
    CHECK(made.succeeded());
    if (made.failed()) return;
    stxlib::WakeChannel channel = static_cast<stxlib::OperationResult<stxlib::WakeChannel>&&>(made).take_value();
    wait_quietly(channel);
}

} // namespace

int main() {
    starts_a_thread();
    waits_with_a_timeout();
    return stxlib_tests::finish("thread_needs_probe");
}
