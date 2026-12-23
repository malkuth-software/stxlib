// The library side of tests/private_module_unload_tests.cpp: a module with
// its own private copy of STXlib (STXLIB_STATE_PRIVATE), loaded twice under
// two names, so that two copies live in one process at once. Each round
// allocates on several threads (a huge mapping among the blocks), keeps one
// block for good, as a never-destroyed static of a real module would
// (rule 1: termination releases nothing), checks that ManagedThread is
// refused (owner ruling B), writes to closed peers through a pipe and a
// loop (each an answer, never a SIGPIPE, with the host program's own
// disposition left as it was), and permits the release at the module's end
// (stxlib/module_release.hpp). The program then unloads the module and
// checks that nothing of it is left.

#include "stxlib/io.hpp"
#include "stxlib/managed_thread.hpp"
#include "stxlib/memory.hpp"
#include "stxlib/module_release.hpp"
#include "stxlib/pipes.hpp"
#include "stxlib/threads.hpp"

#include <cstring>

#include <sys/socket.h>
#include <unistd.h>

namespace {

constexpr stxlib::usize churn_threads = 4;
constexpr stxlib::usize churn_blocks = 512;
// Above stx_minmallocpp's huge limit (512 slices of 64 KiB), so the round
// makes a mapping of its own; the host backend takes it from malloc.
constexpr stxlib::usize huge_bytes = static_cast<stxlib::usize>(40) << 20;

// Kept for good: the module's end must give it back.
void* kept_block = nullptr;

void churn(const stxlib::StopSignal& stop, void* const context) noexcept {
    static_cast<void>(stop);
    int* const failed = static_cast<int*>(context);
    void* blocks[churn_blocks]{};
    for (stxlib::usize index = 0; index < churn_blocks; ++index) {
        const stxlib::usize size = 16 + (index * 97) % 4096;
        blocks[index] = stxlib::memory::allocate(size, 16);
        if (blocks[index] == nullptr) {
            *failed = 1;
            continue;
        }
        std::memset(blocks[index], 0x5a, size);
    }
    // Half go back now; the other half stay, as a thread's leftovers would.
    for (stxlib::usize index = 0; index < churn_blocks; index += 2) {
        if (blocks[index] != nullptr) stxlib::memory::release(blocks[index]);
    }
}

void never_runs(const stxlib::StopSignal& stop, void* const context) noexcept {
    static_cast<void>(stop);
    static_cast<void>(context);
}

// A pipe with no reader refuses the write.
bool pipe_write_refused() noexcept {
    stxlib::OperationResult<stxlib::PipePair> made = stxlib::create_pipe();
    if (made.failed()) return false;
    stxlib::PipePair pair = static_cast<stxlib::OperationResult<stxlib::PipePair>&&>(made).take_value();
    pair.reader.close();
    const stxlib::Byte bytes[4]{};
    const stxlib::OperationStatus written = pair.writer.write_all(stxlib::View<stxlib::Byte>(bytes, 4));
    return written.failed();
}

struct Ended final {
    bool ended{false};
    stxlib::io::StreamEnd::Reason reason{};
};

void note_ended(void* const context, const stxlib::io::StreamId stream, const stxlib::io::StreamEnd& end) noexcept {
    static_cast<void>(stream);
    Ended& seen = *static_cast<Ended*>(context);
    seen.ended = true;
    seen.reason = end.reason;
}

// A loop's stream whose peer is gone: the send is written to a closed
// socket, and the stream ends.
bool loop_write_refused() noexcept {
    int ends[2]{-1, -1};
    if (::socketpair(AF_UNIX, SOCK_STREAM, 0, ends) != 0) return false;
    static_cast<void>(::close(ends[1]));
    stxlib::OperationResult<stxlib::io::Loop> made = stxlib::io::Loop::create(stxlib::io::LoopLimits{});
    if (made.failed()) {
        static_cast<void>(::close(ends[0]));
        return false;
    }
    stxlib::io::Loop loop = static_cast<stxlib::OperationResult<stxlib::io::Loop>&&>(made).take_value();
    Ended seen{};
    stxlib::io::StreamEvents events{};
    events.context = &seen;
    events.ended = &note_ended;
    const stxlib::OperationResult<stxlib::io::StreamId> stream = loop.adopt(
        static_cast<stxlib::i64>(ends[0]), stxlib::io::HandleKind::socket, stxlib::io::StreamOptions{}, events);
    if (stream.failed()) return false;
    const stxlib::Byte line[2]{static_cast<stxlib::Byte>('x'), static_cast<stxlib::Byte>('\n')};
    static_cast<void>(loop.send(*stream.value(), stxlib::View<stxlib::Byte>(line, 2)));
    for (int pass = 0; pass < 64 && !seen.ended; ++pass) {
        if (loop.serve(stxlib::io::Wait::poll).failed()) return false;
    }
    return seen.ended;
}

} // namespace

extern "C" __attribute__((visibility("default"))) int stxlib_private_module_round() noexcept {
    if (!stxlib::module_state_private()) return 1;
    stxlib::hold_module_release();
    // Ruling B: no ManagedThread, and so none of its handlers, in a guest.
    stxlib::ManagedThread managed;
    const stxlib::OperationStatus refused = managed.start(&never_runs, nullptr, stxlib::ManagedThreadBudget{});
    if (!refused.failed()) return 2;
    int failed = 0;
    stxlib::Thread threads[churn_threads];
    for (stxlib::usize index = 0; index < churn_threads; ++index) {
        stxlib::OperationResult<stxlib::Thread> started = stxlib::Thread::start(&churn, &failed);
        if (started.failed()) return 3;
        threads[index] = static_cast<stxlib::Thread&&>(*started.value());
    }
    for (stxlib::usize index = 0; index < churn_threads; ++index) {
        static_cast<void>(threads[index].join());
    }
    if (failed != 0) return 4;
    void* const huge = stxlib::memory::allocate(huge_bytes, 16);
    if (huge == nullptr) return 5;
    std::memset(huge, 0x33, 4096);
    kept_block = stxlib::memory::allocate(4096, 64);
    if (kept_block == nullptr) return 6;
    if (!pipe_write_refused()) return 7;
    if (!loop_write_refused()) return 8;
    // Nothing of the module runs past this call.
    stxlib::permit_module_release();
    return 0;
}
