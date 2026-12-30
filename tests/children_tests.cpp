// Tests of child processes and the desktop module (include/stxlib/
// children.hpp, desktop.hpp), ported from the children and desktop parts of
// stx_auxlib's tests/capabilities_tests.cpp at b6e330a. Tested, not proved
// (proofs/REPORT.md).
//
// The child processes are this program itself, started with a mode:
//   echo <arguments...>   prints each argument on its own line
//   exit <status>         exits with that status
//   sleep                 sleeps ten seconds
//   sigpipe               prints whether SIGPIPE is ignored (POSIX)
//   descriptor <n>        prints whether descriptor n is open (POSIX)
//   relay                 starts "echo relayed" with ChildStreams::inherit
//                         and exits with 0 when it ran and exited with 0
// read_output's read is an io::BlockingEdge's: a context ends it while the
// child holds the pipe open.
// Process lists grown from a ManagedThread run (the abandoned children)
// stay out of the run's arena (POSIX, where the list exists).
// The desktop functions are checked only for what they refuse, so the tests
// never open a browser or a file manager.
//
// On Windows, main's arguments are in the ANSI code page and stdout turns
// "\n" into "\r\n", so echo reads its arguments as UTF-8 from the wide
// command line (the CommandLineToArgvW rules children.hpp promises) and
// writes standard output in binary mode.

#include "stxlib/capabilities.hpp"
#include "stxlib/channels.hpp"
#include "stxlib/children.hpp"
#include "stxlib/clocks.hpp"
#include "stxlib/desktop.hpp"
#include "stxlib/managed_thread.hpp"
#include "stxlib/memory.hpp"
#include "stxlib/path.hpp"
#include "stxlib/text.hpp"

#include "test_support.hpp"

#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <fcntl.h>
#include <io.h>
#include <windows.h>
#include <shellapi.h>
#else
#include <fcntl.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#if defined(__FreeBSD__)
#include <sys/param.h>
#endif
#endif

namespace {

using stxlib::Buffer;
using stxlib::Byte;
using stxlib::Child;
using stxlib::ChildEnd;
using stxlib::ChildRequest;
using stxlib::ChildStreams;
using stxlib::Duration;
using stxlib::ErrorKind;
using stxlib::HostCode;
using stxlib::OperationResult;
using stxlib::OperationStatus;
using stxlib::TextView;
using stxlib::usize;

TextView view_of(const std::string& text) {
    OperationResult<TextView> valid = stxlib::validate_utf8(text.data(), text.size());
    const TextView result = valid.succeeded() ? *valid.value() : TextView("");
    return result;
}

template <typename Value>
ErrorKind kind_of(const OperationResult<Value>& result) {
    const ErrorKind kind = result.succeeded() ? static_cast<ErrorKind>(0) : (*result.error()).kind();
    return kind;
}

ErrorKind kind_of(const OperationStatus& status) {
    const ErrorKind kind = status.succeeded() ? static_cast<ErrorKind>(0) : (*status.error()).kind();
    return kind;
}

template <typename Value>
HostCode code_of(const OperationResult<Value>& result) {
    const HostCode code = result.succeeded() ? HostCode::none : static_cast<HostCode>((*result.error()).code());
    return code;
}

HostCode code_of(const OperationStatus& status) {
    const HostCode code = status.succeeded() ? HostCode::none : static_cast<HostCode>((*status.error()).code());
    return code;
}

std::string self_program() {
    OperationResult<stxlib::Path> self = stxlib::current_executable();
    CHECK(self.succeeded());
    if (self.failed()) return std::string();
    // The test's own build directory has a Unicode name.
    const stxlib::PathText text = (*self.value()).text();
    CHECK(text.is_unicode());
    std::string result(text.data(), text.count());
    return result;
}

// Starts this program with `arguments`; an empty Child when it fails.
Child start_self(const std::vector<std::string>& arguments, const ChildStreams streams, const bool detached = false) {
    const std::string program = self_program();
    std::vector<stxlib::PathText> views;
    for (const std::string& argument : arguments) views.push_back(view_of(argument));
    const ChildRequest request{.program = view_of(program),
                               .arguments = stxlib::View<stxlib::PathText>(views.data(), views.size()),
                               .streams = streams,
                               .detached = detached};
    OperationResult<Child> started = Child::start(request);
    CHECK(started.succeeded());
    if (started.failed()) return Child();
    Child result = static_cast<OperationResult<Child>&&>(started).take_value();
    return result;
}

std::string output_text(Child& child, const usize limit) {
    OperationResult<Buffer<Byte>> output = child.read_output(limit);
    CHECK(output.succeeded());
    if (output.failed()) return std::string();
    const stxlib::View<Byte> view = (*output.value()).view();
    std::string result(reinterpret_cast<const char*>(view.data()), view.count());
    return result;
}

bool exited_with(const OperationResult<ChildEnd>& end, const stxlib::u32 status) {
    const bool result = end.succeeded() && (*end.value()).exit_status() != nullptr && *(*end.value()).exit_status() == status;
    return result;
}

void availability() {
    CHECK(stxlib::capability_supported(stxlib::Capability::child_processes));
    CHECK(stxlib::capability_supported(stxlib::Capability::current_executable));
    const std::string self = self_program();
    OperationResult<stxlib::Path> parsed = stxlib::Path::parse(view_of(self));
    CHECK(parsed.succeeded() && (*parsed.value()).is_absolute());
}

void child_requests() {
    const ChildRequest empty{};
    const OperationResult<Child> no_program = Child::start(empty);
    CHECK(kind_of(no_program) == ErrorKind::invalid_argument && code_of(no_program) == HostCode::empty_request);
    const std::string program = self_program();
    const stxlib::PathText with_nul[] = {TextView("a\0b")};
    const ChildRequest nul_request{.program = view_of(program), .arguments = stxlib::View<stxlib::PathText>(with_nul)};
    const OperationResult<Child> nul = Child::start(nul_request);
    CHECK(kind_of(nul) == ErrorKind::invalid_argument && code_of(nul) == HostCode::invalid_value);
    const ChildRequest missing{.program = "/nonexistent-stxlib/program"};
    CHECK(kind_of(Child::start(missing)) == ErrorKind::not_found);
    const ChildRequest unlisted{.program = "stxlib-no-such-program"};
    CHECK(kind_of(Child::start(unlisted)) == ErrorKind::not_found);
}

void child_output_and_status() {
    // Arguments reach the child exactly: spaces, quotes, backslashes, an
    // empty argument and UTF-8 are not reinterpreted by any shell.
    const std::vector<std::string> words = {"plain", "two words", "quote\"inside", "back\\slash\\", "",
                                            "caf\xc3\xa9 \xf0\x9f\x98\x80", "$HOME;rm -rf /"};
    std::vector<std::string> arguments = {"echo"};
    arguments.insert(arguments.end(), words.begin(), words.end());
    Child echo = start_self(arguments, ChildStreams::capture);
    std::string expected;
    for (const std::string& word : words) expected += word + "\n";
    const std::string echoed = output_text(echo, 4096);
    CHECK(echoed == expected);
    if (echoed != expected) {
        // The bytes, so an invisible difference shows in a CI log.
        std::fprintf(stderr, "echo output (%lu bytes):", static_cast<unsigned long>(echoed.size()));
        for (const char byte : echoed) std::fprintf(stderr, " %02x", static_cast<unsigned>(static_cast<unsigned char>(byte)));
        std::fprintf(stderr, "\nexpected (%lu bytes)\n", static_cast<unsigned long>(expected.size()));
    }
    const OperationResult<ChildEnd> echo_end = echo.wait(Duration::seconds(30));
    CHECK(exited_with(echo_end, 0));
    const OperationResult<ChildEnd> twice = echo.wait(Duration::seconds(1));
    CHECK(kind_of(twice) == ErrorKind::invalid_argument && code_of(twice) == HostCode::invalid_state);
    CHECK(code_of(echo.read_output(16)) == HostCode::invalid_state);
    Child exiting = start_self({"exit", "3"}, ChildStreams::discard);
    CHECK(exited_with(exiting.wait(Duration::seconds(30)), 3));
    // Over the limit: too_long, after the child's output is drained.
    Child chatty = start_self({"echo", std::string(5000, 'x')}, ChildStreams::capture);
    const OperationResult<Buffer<Byte>> clipped = chatty.read_output(100);
    CHECK(kind_of(clipped) == ErrorKind::limit_exceeded && code_of(clipped) == HostCode::too_long);
    CHECK(chatty.wait(Duration::seconds(30)).succeeded());
    // A detached child (its own session) still starts, exits and is waited for.
    Child detached = start_self({"exit", "5"}, ChildStreams::discard, true);
    CHECK(exited_with(detached.wait(Duration::seconds(30)), 5));
    // The read is the io layer's (an io::BlockingEdge): a context ends it
    // while the child keeps its output open (it sleeps ten seconds), well
    // before the child would close the pipe.
    Child sleeper = start_self({"sleep"}, ChildStreams::capture);
    stxlib::Context reading(stxlib::IntervalTime::now().after(Duration::milliseconds(200)));
    const stxlib::IntervalTime read_started = stxlib::IntervalTime::now();
    const OperationResult<Buffer<Byte>> cut = sleeper.read_output(4096, reading);
    CHECK(kind_of(cut) == ErrorKind::interrupted);
    CHECK(stxlib::IntervalTime::now() < read_started.after(Duration::seconds(5)));
    CHECK(code_of(sleeper.read_output(16)) == HostCode::invalid_state);
    CHECK(sleeper.kill().succeeded());
    CHECK(sleeper.wait(Duration::seconds(30)).succeeded());
    // A context that does not end changes nothing.
    Child echoed_once = start_self({"echo", "once"}, ChildStreams::capture);
    const stxlib::Context patient;
    const OperationResult<Buffer<Byte>> whole = echoed_once.read_output(64, patient);
    CHECK(whole.succeeded() && (*whole.value()).count() == 5);
    CHECK(exited_with(echoed_once.wait(Duration::seconds(30)), 0));
    Child no_capture = start_self({"exit", "0"}, ChildStreams::discard);
    CHECK(code_of(no_capture.read_output(16)) == HostCode::invalid_state);
    CHECK(no_capture.wait(Duration::seconds(30)).succeeded());
    // An empty Child refuses every call.
    Child nothing;
    CHECK(!nothing.started());
    CHECK(code_of(nothing.wait(Duration())) == HostCode::invalid_state);
    CHECK(code_of(nothing.kill()) == HostCode::invalid_state);
}

// A Path's text reaches the child losslessly (D13 a), host names that are
// not valid Unicode included: on POSIX the escaped bytes (and ':' and '\'),
// on Windows the unpaired surrogates. The child prints each argument's host
// units in hex.
void lossless_arguments() {
    const std::string program = self_program();
#if defined(_WIN32)
    const stxlib::u16 units[] = {stxlib::u16{'a'}, 0xd800, stxlib::u16{'b'}, 0xdc01};
    OperationResult<stxlib::Path> odd = stxlib::Path::from_windows_name(units, 4);
    const std::string expected = "0061 d800 0062 dc01\n";
#else
    const char bytes[] = {'a', static_cast<char>(0xff), ':', 'b', '\\', static_cast<char>(0xc3)};
    OperationResult<stxlib::Path> odd = stxlib::Path::from_posix_name(bytes, sizeof(bytes));
    const std::string expected = "61 ff 3a 62 5c c3\n";
#endif
    CHECK(odd.succeeded());
    if (odd.failed()) return;
    CHECK(!(*odd.value()).text().is_unicode());
    const stxlib::PathText arguments[] = {"hex", (*odd.value()).text()};
    const ChildRequest request{.program = view_of(program),
                               .arguments = stxlib::View<stxlib::PathText>(arguments),
                               .streams = ChildStreams::capture};
    OperationResult<Child> started = Child::start(request);
    CHECK(started.succeeded());
    if (started.failed()) return;
    Child child = static_cast<OperationResult<Child>&&>(started).take_value();
    const std::string printed = output_text(child, 4096);
    CHECK(printed == expected);
    if (printed != expected) std::fprintf(stderr, "hex child printed: %s", printed.c_str());
    CHECK(exited_with(child.wait(Duration::seconds(30)), 0));
    // Plain Unicode arguments keep ':' and '\' as themselves.
    const stxlib::PathText plain[] = {"hex", "a:\\"};
    const ChildRequest plain_request{.program = view_of(program),
                                     .arguments = stxlib::View<stxlib::PathText>(plain),
                                     .streams = ChildStreams::capture};
    OperationResult<Child> plain_started = Child::start(plain_request);
    CHECK(plain_started.succeeded());
    if (plain_started.succeeded()) {
        Child plain_child = static_cast<OperationResult<Child>&&>(plain_started).take_value();
#if defined(_WIN32)
        CHECK(output_text(plain_child, 4096) == "0061 003a 005c\n");
#else
        CHECK(output_text(plain_child, 4096) == "61 3a 5c\n");
#endif
        CHECK(exited_with(plain_child.wait(Duration::seconds(30)), 0));
    }
#if !defined(_WIN32)
    // A surrogate that is not a byte's escape names no POSIX string.
    OperationResult<stxlib::Path> foreign = stxlib::Path::parse_wtf8("a\xed\xa0\x80", 4);
    CHECK(foreign.succeeded());
    if (foreign.succeeded()) {
        const stxlib::PathText refused_arguments[] = {"hex", (*foreign.value()).text()};
        const ChildRequest refused_request{.program = view_of(program),
                                           .arguments = stxlib::View<stxlib::PathText>(refused_arguments)};
        const OperationResult<Child> refused = Child::start(refused_request);
        CHECK(kind_of(refused) == ErrorKind::invalid_argument && code_of(refused) == HostCode::invalid_value);
    }
#endif
}

void timeouts_and_kill() {
    Child sleeper = start_self({"sleep"}, ChildStreams::discard);
    const stxlib::IntervalTime before = stxlib::IntervalTime::now();
    const OperationResult<ChildEnd> timed = sleeper.wait(Duration::milliseconds(50));
    CHECK(kind_of(timed) == ErrorKind::limit_exceeded && code_of(timed) == HostCode::timed_out);
    CHECK(stxlib::IntervalTime::now().since(before) >= Duration::milliseconds(50));
    CHECK(code_of(sleeper.wait(Duration())) == HostCode::timed_out);
    CHECK(sleeper.kill().succeeded());
    const OperationResult<ChildEnd> killed = sleeper.wait(Duration::seconds(30));
    CHECK(killed.succeeded());
#if !defined(_WIN32)
    CHECK(killed.succeeded() && (*killed.value()).signal() != nullptr && *(*killed.value()).signal() == SIGKILL);
#endif
    CHECK(code_of(sleeper.kill()) == HostCode::invalid_state);
    // Abandoned children are released without blocking the owner.
    for (int index = 0; index < 4; ++index) {
        const Child abandoned = start_self({"exit", "0"}, ChildStreams::discard);
    }
    Child later = start_self({"exit", "0"}, ChildStreams::discard);
    CHECK(later.wait(Duration::seconds(30)).succeeded());
    // Moving transfers the child.
    Child first = start_self({"exit", "7"}, ChildStreams::discard);
    Child second(static_cast<Child&&>(first));
    CHECK(!first.started() && second.started());
    CHECK(exited_with(second.wait(Duration::seconds(30)), 7));
}

#if !defined(_WIN32)
// Children start with default signal handling whatever the parent ignores.
void children_reset_signals() {
    struct sigaction ignore {};
    ignore.sa_handler = SIG_IGN;
    struct sigaction previous {};
    CHECK(::sigaction(SIGPIPE, &ignore, &previous) == 0);
    Child child = start_self({"sigpipe"}, ChildStreams::capture);
    CHECK(output_text(child, 64) == "default\n");
    CHECK(child.wait(Duration::seconds(30)).succeeded());
    (void)::sigaction(SIGPIPE, &previous, nullptr);
}

// A descriptor the parent opened without close-on-exec does not reach the
// child where the C library can close it (A-stxlib-hosted-01-F6; the hosts
// children.hpp lists); elsewhere it is inherited, as documented.
void descriptors_not_inherited() {
#if defined(__APPLE__) || (defined(__GLIBC__) && (__GLIBC__ > 2 || (__GLIBC__ == 2 && __GLIBC_MINOR__ >= 34))) || \
    (defined(__FreeBSD__) && defined(__FreeBSD_version) && __FreeBSD_version >= 1301000)
    const int leaked = ::open("/dev/null", O_RDONLY); // deliberately without O_CLOEXEC
    CHECK(leaked > 2);
    if (leaked <= 2) return;
    Child child = start_self({"descriptor", std::to_string(leaked)}, ChildStreams::capture);
    CHECK(output_text(child, 64) == "closed\n");
    CHECK(exited_with(child.wait(Duration::seconds(30)), 0));
    (void)::close(leaked);
#endif
}

// A child reaped elsewhere leaves the running phase (A-stxlib-hosted-01-F5):
// with SIGCHLD ignored the host reaps it, waitpid reports ECHILD, and kill
// is refused rather than signalling a process id that may be reused.
void child_reaped_elsewhere() {
    struct sigaction ignore {};
    ignore.sa_handler = SIG_IGN;
    struct sigaction previous {};
    CHECK(::sigaction(SIGCHLD, &ignore, &previous) == 0);
    Child child = start_self({"exit", "0"}, ChildStreams::discard);
    const OperationResult<ChildEnd> end = child.wait(Duration::seconds(30));
    CHECK(end.failed() && code_of(end) != HostCode::timed_out);
    CHECK(code_of(child.kill()) == HostCode::invalid_state);
    CHECK(code_of(child.wait(Duration())) == HostCode::invalid_state);
    (void)::sigaction(SIGCHLD, &previous, nullptr);
}

// Abandoned children (children_posix.cpp, abandon): the class is a child
// destroyed while running and then never reaped, a zombie for the
// process's life. The list held 256 before layout 23 and dropped the rest;
// this abandons more than that, every child still running, lets them all
// end, and asserts each was reaped by STXlib and none is left a zombie.
constexpr usize old_abandoned_capacity = 256;
constexpr usize abandoned_children_started = old_abandoned_capacity + 64;

// What a child looks like from here without reaping it (waitid, WNOWAIT).
enum class ChildSeen : stxlib::u8 {
    running = 0,
    zombie = 1,
    reaped = 2,
};

ChildSeen seen(const pid_t child) {
    siginfo_t information{};
    const int found = ::waitid(P_PID, static_cast<id_t>(child), &information, WEXITED | WNOHANG | WNOWAIT);
    if (found < 0) return ChildSeen::reaped;
    const ChildSeen result = information.si_pid == 0 ? ChildSeen::running : ChildSeen::zombie;
    return result;
}

// The children left zombies, as the list before layout 23 would leave
// them: a table of `capacity` that drops every child past it (none of the
// children ends before the last is abandoned, so no pass frees room).
usize bounded_list_lost(const usize children, const usize capacity) {
    usize listed = 0;
    usize lost = 0;
    for (usize index = 0; index < children; ++index) {
        if (listed == capacity) {
            lost = lost + 1;
        } else {
            listed = listed + 1;
        }
    }
    return lost;
}

// Each bounded wait of abandoned_children_never_lost: 2,000 rounds of
// 10 ms, 20 s at most.
constexpr int abandoned_wait_rounds = 2000;

// The process id a gate child wrote to `path`, or 0 while there is none
// (the child writes a temporary name and renames it, so a file that exists
// is whole).
pid_t pid_from_file(const std::string& path) {
    std::FILE* const file = std::fopen(path.c_str(), "r");
    if (file == nullptr) return 0;
    long value = 0;
    const int read = std::fscanf(file, "%ld", &value);
    (void)std::fclose(file);
    const pid_t result = read == 1 ? static_cast<pid_t>(value) : 0;
    return result;
}

// Starts and waits for one short child, which runs a reaping pass first.
void run_reaping_pass() {
    Child pass = start_self({"exit", "0"}, ChildStreams::discard);
    CHECK(pass.wait(Duration::seconds(30)).succeeded());
}

void abandoned_children_never_lost() {
    // Negative control: the same count against the old table loses
    // children, so a lost count of 0 below is a finding, not a vacuity.
    CHECK(bounded_list_lost(abandoned_children_started, old_abandoned_capacity) == 64);
    CHECK(bounded_list_lost(old_abandoned_capacity, old_abandoned_capacity) == 0);
    // And the check sees a zombie: a child of this process's own, not
    // STXlib's, left unreaped until it is seen.
    const pid_t unreaped = ::fork();
    if (unreaped == 0) ::_exit(0);
    CHECK(unreaped > 0);
    if (unreaped > 0) {
        ChildSeen state = seen(unreaped);
        for (int round = 0; round < 600 && state == ChildSeen::running; ++round) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            state = seen(unreaped);
        }
        CHECK(state == ChildSeen::zombie);
        (void)::waitpid(unreaped, nullptr, 0);
        CHECK(seen(unreaped) == ChildSeen::reaped);
    }
    // The children report their process ids in files of a directory of
    // this run's own, not on a stream, so nothing waits on a child's
    // output; all are started, and abandoned, before any is waited for.
    // Every wait below is bounded (abandoned_wait_rounds), so a regression
    // fails in seconds instead of hanging.
    const char* const temporary = std::getenv("TMPDIR");
    const std::string directory = std::string(temporary != nullptr && temporary[0] != 0 ? temporary : "/tmp") +
                                  "/stxlib-abandon-" + std::to_string(::getpid());
    const std::string gate = directory + "/gate";
    CHECK(::mkdir(directory.c_str(), 0700) == 0);
    usize started = 0;
    for (usize index = 0; index < abandoned_children_started; ++index) {
        // Destroyed at once, while it waits for the gate: abandoned.
        const Child child = start_self({"gate", directory, std::to_string(index)}, ChildStreams::discard);
        if (!child.started()) break;
        started = started + 1;
    }
    CHECK(started == abandoned_children_started);
    std::vector<pid_t> children;
    for (int round = 0; round < abandoned_wait_rounds && children.size() != started; ++round) {
        children.clear();
        for (usize index = 0; index < started; ++index) {
            const pid_t child = pid_from_file(directory + "/" + std::to_string(index));
            if (child <= 0) break;
            children.push_back(child);
        }
        if (children.size() != started) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    CHECK(children.size() == started);
    usize running_at_abandon = 0;
    for (const pid_t child : children) {
        if (seen(child) == ChildSeen::running) running_at_abandon = running_at_abandon + 1;
    }
    CHECK(running_at_abandon == children.size());
    // The gate opens even after a failure above, so no child outlives the test.
    std::FILE* const opened = std::fopen(gate.c_str(), "w");
    CHECK(opened != nullptr);
    if (opened != nullptr) (void)std::fclose(opened);
    // Every child ends; a pass then reaps every one that has.
    usize running = children.size();
    for (int round = 0; round < abandoned_wait_rounds && running != 0; ++round) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        running = 0;
        for (const pid_t child : children) {
            if (seen(child) == ChildSeen::running) running = running + 1;
        }
    }
    CHECK(running == 0);
    run_reaping_pass();
    usize lost = 0;
    for (const pid_t child : children) {
        if (seen(child) == ChildSeen::zombie) lost = lost + 1;
    }
    CHECK(lost == 0);
    for (const pid_t child : children) {
        if (seen(child) == ChildSeen::zombie) (void)::waitpid(child, nullptr, 0);
    }
    for (usize index = 0; index < started; ++index) (void)std::remove((directory + "/" + std::to_string(index)).c_str());
    (void)std::remove(gate.c_str());
    (void)::rmdir(directory.c_str());
}
#endif

#if !defined(_WIN32) && !defined(STXLIB_STATE_PRIVATE)
// What one run of process_lists_outlive_a_run does: abandons `count` gated
// children (each Child destroyed while it waits), so the process's
// abandoned list grows on the run; with `keep_block`, the negative control,
// it also keeps one block of the ordinary allocator, as process state grown
// without the process's own path would.
struct AbandonOnRun final {
    std::string directory;
    usize count{0};
    bool keep_block{false};
    void* kept{nullptr};
    usize started{0};
};

void abandons_on_run(const stxlib::StopSignal& stop, void* const context) noexcept {
    static_cast<void>(stop);
    AbandonOnRun& run = *static_cast<AbandonOnRun*>(context);
    for (usize index = 0; index < run.count; ++index) {
        const Child child = start_self({"gate", run.directory, std::to_string(index)}, ChildStreams::discard);
        if (!child.started()) break;
        run.started = run.started + 1;
    }
    if (run.keep_block) run.kept = stxlib::memory::allocate_at_least(64, alignof(stxlib::i64)).address;
}

// Runs one AbandonOnRun to its end and answers the bytes its arena still
// lends out afterwards; opens the gate and reaps, so no child outlives it.
stxlib::u64 arena_left_by(AbandonOnRun& run) {
    CHECK(::mkdir(run.directory.c_str(), 0700) == 0);
    stxlib::u64 left = 0;
    {
        stxlib::ManagedThread thread;
        CHECK(thread.start(&abandons_on_run, &run, stxlib::ManagedThreadBudget{}).succeeded());
        thread.await_end();
        CHECK(thread.state() == stxlib::ManagedThreadState::ended);
        left = thread.diagnostics().arena_bytes_in_use;
    }
    stxlib::memory::release(run.kept);
    run.kept = nullptr;
    const std::string gate = run.directory + "/gate";
    std::FILE* const opened = std::fopen(gate.c_str(), "w");
    CHECK(opened != nullptr);
    if (opened != nullptr) (void)std::fclose(opened);
    for (usize index = 0; index < run.started; ++index) {
        const std::string named = run.directory + "/" + std::to_string(index);
        for (int round = 0; round < abandoned_wait_rounds && pid_from_file(named) == 0; ++round) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    run_reaping_pass();
    for (usize index = 0; index < run.started; ++index) {
        (void)std::remove((run.directory + "/" + std::to_string(index)).c_str());
    }
    (void)std::remove(gate.c_str());
    (void)::rmdir(run.directory.c_str());
    return left;
}

// The class: state the process owns, grown from a ManagedThread run, never
// lives in the run's arena (a kill returns that arena at once, and every
// later caller would read pages without access). Run first among the
// abandoning cases, so the list starts small and 40 abandons on the run
// grow it at least once. The negative control keeps one ordinary block on
// a run and must be seen in its arena, so a 0 below is the product's, not
// a blind observation.
void process_lists_outlive_a_run() {
    CHECK(stxlib::instantiate_managed_threads(stxlib::default_managed_thread_configuration()).succeeded());
    const char* const temporary = std::getenv("TMPDIR");
    const std::string base = std::string(temporary != nullptr && temporary[0] != 0 ? temporary : "/tmp") +
                             "/stxlib-run-abandon-" + std::to_string(::getpid());
    AbandonOnRun control{.directory = base + "-control", .count = 1, .keep_block = true};
    CHECK(arena_left_by(control) != 0);
    AbandonOnRun grown{.directory = base, .count = 40, .keep_block = false};
    CHECK(arena_left_by(grown) == 0);
    CHECK(grown.started == 40);
}
#endif
#if defined(STXLIB_STATE_PRIVATE)
// A guest module has no ManagedThread (managed_thread.hpp, refused_in_guest):
// instantiation is refused, so there is no run to abandon.
void process_lists_outlive_a_run() {
    const stxlib::OperationStatus made =
        stxlib::instantiate_managed_threads(stxlib::default_managed_thread_configuration());
    CHECK(made.failed() && (*made.error()).kind() == stxlib::ErrorKind::unsupported);
}
#endif

// A child started with ChildStreams::inherit writes to its parent's own
// standard output (A-stxlib-hosted-01-F3: on Windows the handles must be
// inheritable and in the handle list). The relay child is started with its
// output captured, so the grandchild's line reaches this test only through
// the relay's inherited handle.
void inherited_streams() {
    Child relay = start_self({"relay"}, ChildStreams::capture);
    CHECK(output_text(relay, 256) == "relayed\n");
    CHECK(exited_with(relay.wait(Duration::seconds(30)), 0));
}

#if defined(_WIN32)
// Windows starts only programs it resolved itself (children.hpp).
//   - A .bat or .cmd program would run through cmd.exe, whose parsing no
//     quoting of the arguments survives (CVE-2024-24576, "BatBadBut"), so it
//     is refused, whatever its case and with the trailing dots and spaces
//     Windows strips from a name. Refused before the file is looked for.
//   - A ':' past a drive letter (an alternate stream) is refused.
//   - A bare name is searched for in PATH only, never in the current
//     directory (A-stxlib-hosted-01-F2): a copy of this program planted in
//     the current directory under a fresh name is not found.
void windows_program_resolution() {
    const TextView refused[] = {"C:/nonexistent-stxlib/probe.cmd", "C:/nonexistent-stxlib/PROBE.BAT",
                                "C:/nonexistent-stxlib/probe.bat.", "C:/nonexistent-stxlib/probe.Cmd. .",
                                "C:/nonexistent-stxlib/probe.bat ", "C:/nonexistent-stxlib/x.exe:stream",
                                "x:y:z"};
    for (const TextView program : refused) {
        const ChildRequest request{.program = program};
        const OperationResult<Child> started = Child::start(request);
        CHECK(kind_of(started) == ErrorKind::invalid_argument && code_of(started) == HostCode::invalid_value);
    }

    wchar_t self[32768];
    const DWORD self_length = GetModuleFileNameW(nullptr, self, 32768);
    CHECK(self_length > 0 && self_length < 32768);
    wchar_t temporary[MAX_PATH + 1];
    const DWORD temporary_length = GetTempPathW(MAX_PATH + 1, temporary);
    CHECK(temporary_length > 0 && temporary_length <= MAX_PATH);
    if (self_length == 0 || self_length >= 32768 || temporary_length == 0 || temporary_length > MAX_PATH) return;
    const std::wstring directory = std::wstring(temporary, temporary_length) + L"stxlib-planted-" +
                                   std::to_wstring(GetCurrentProcessId());
    const std::wstring planted = directory + L"\\stxlib-planted-probe.exe";
    CHECK(CreateDirectoryW(directory.c_str(), nullptr) != 0);
    CHECK(CopyFileW(self, planted.c_str(), TRUE) != 0);
    wchar_t previous[32768];
    const DWORD previous_length = GetCurrentDirectoryW(32768, previous);
    CHECK(previous_length > 0 && previous_length < 32768);
    if (previous_length > 0 && previous_length < 32768 && SetCurrentDirectoryW(directory.c_str()) != 0) {
        const ChildRequest bare{.program = "stxlib-planted-probe"};
        const OperationResult<Child> by_bare_name = Child::start(bare);
        CHECK(kind_of(by_bare_name) == ErrorKind::not_found);
        const ChildRequest with_extension{.program = "stxlib-planted-probe.exe"};
        CHECK(kind_of(Child::start(with_extension)) == ErrorKind::not_found);
        CHECK(SetCurrentDirectoryW(previous) != 0);
    }
    (void)DeleteFileW(planted.c_str());
    (void)RemoveDirectoryW(directory.c_str());
}
#endif

void desktop_refusals() {
    // Links holding a character Windows' handler command line could split
    // on are refused on every host (A-stxlib-hosted-01-F10).
    const TextView refused[] = {"-x", "--help", "file:///etc/passwd", "javascript:alert(1)",
                                "relative/path", "https://example.com/\nsecond", "",
                                "https://example.com/a b", "https://example.com/\" --new-window",
                                "https://example.com/<x>", "https://example.com/a\\b", "https://example.com/a^b",
                                "https://example.com/a`b", "https://example.com/a|b", "mailto:a@example.com?subject=a b"};
    for (const TextView target : refused) {
        const OperationStatus status = stxlib::open_with_desktop(target);
        CHECK(kind_of(status) == ErrorKind::invalid_argument && code_of(status) == HostCode::invalid_value);
        const OperationStatus link = stxlib::open_link_with_desktop(target);
        CHECK(kind_of(link) == ErrorKind::invalid_argument && code_of(link) == HostCode::invalid_value);
    }
    // The link-only entry refuses every path, absolute ones included: a
    // path that names a program would run it (A-stxlib-include-01-F8).
    const TextView paths[] = {"/bin/sh", "/usr/bin/env", "C:/Windows/System32/cmd.exe", "/"};
    for (const TextView target : paths) {
        const OperationStatus status = stxlib::open_link_with_desktop(target);
        CHECK(kind_of(status) == ErrorKind::invalid_argument && code_of(status) == HostCode::invalid_value);
    }
    OperationResult<stxlib::Path> relative = stxlib::Path::parse("some/file");
    CHECK(relative.succeeded());
    if (relative.succeeded()) {
        const OperationStatus status = stxlib::reveal_in_file_manager(*relative.value());
        CHECK(kind_of(status) == ErrorKind::invalid_argument);
    }
#if !defined(_WIN32)
    // A drive path is not absolute on a POSIX host.
    OperationResult<stxlib::Path> drive = stxlib::Path::parse("C:/x");
    CHECK(drive.succeeded() && kind_of(stxlib::reveal_in_file_manager(*drive.value())) == ErrorKind::invalid_argument);
#endif
}

#if defined(_WIN32)
// This process's arguments as UTF-8, parsed from the wide command line.
std::vector<std::string> utf8_arguments() {
    std::vector<std::string> result;
    int count = 0;
    wchar_t** const wide = CommandLineToArgvW(GetCommandLineW(), &count);
    if (wide == nullptr) return result;
    for (int index = 0; index < count; ++index) {
        const int bytes = WideCharToMultiByte(CP_UTF8, 0, wide[index], -1, nullptr, 0, nullptr, nullptr);
        if (bytes <= 0) continue;
        std::string argument(static_cast<std::size_t>(bytes), '\0');
        WideCharToMultiByte(CP_UTF8, 0, wide[index], -1, argument.data(), bytes, nullptr, nullptr);
        argument.resize(static_cast<std::size_t>(bytes - 1)); // drops the converted terminator
        result.push_back(argument);
    }
    LocalFree(wide);
    return result;
}
#endif

int echo_arguments(const int argument_count, char** const arguments) {
#if defined(_WIN32)
    (void)argument_count;
    (void)arguments;
    _setmode(_fileno(stdout), _O_BINARY);
    const std::vector<std::string> words = utf8_arguments();
    for (usize index = 2; index < words.size(); ++index) std::printf("%s\n", words[index].c_str());
#else
    for (int index = 2; index < argument_count; ++index) std::printf("%s\n", arguments[index]);
#endif
    return 0;
}

// Prints each argument after the mode as its host units in hex, one line
// per argument: bytes on POSIX, UTF-16 units on Windows.
int hex_arguments(const int argument_count, char** const arguments) {
#if defined(_WIN32)
    (void)argument_count;
    (void)arguments;
    _setmode(_fileno(stdout), _O_BINARY);
    int count = 0;
    wchar_t** const wide = CommandLineToArgvW(GetCommandLineW(), &count);
    if (wide == nullptr) return 3;
    for (int index = 2; index < count; ++index) {
        for (const wchar_t* unit = wide[index]; *unit != 0; ++unit) {
            std::printf("%s%04x", unit == wide[index] ? "" : " ", static_cast<unsigned>(static_cast<stxlib::u16>(*unit)));
        }
        std::printf("\n");
    }
    LocalFree(wide);
#else
    for (int index = 2; index < argument_count; ++index) {
        for (const char* byte = arguments[index]; *byte != 0; ++byte) {
            std::printf("%s%02x", byte == arguments[index] ? "" : " ", static_cast<unsigned>(static_cast<unsigned char>(*byte)));
        }
        std::printf("\n");
    }
#endif
    return 0;
}

int child_mode(const int argument_count, char** const arguments) {
    const std::string mode = arguments[1];
    if (mode == "echo") return echo_arguments(argument_count, arguments);
    if (mode == "hex") return hex_arguments(argument_count, arguments);
    if (mode == "exit" && argument_count == 3) return std::atoi(arguments[2]);
    if (mode == "sleep") {
        std::this_thread::sleep_for(std::chrono::seconds(10));
        return 0;
    }
    if (mode == "relay") {
        const std::string program = self_program();
        const stxlib::PathText words[] = {TextView("echo"), TextView("relayed")};
        const ChildRequest request{.program = view_of(program),
                                   .arguments = stxlib::View<stxlib::PathText>(words),
                                   .streams = ChildStreams::inherit};
        OperationResult<Child> started = Child::start(request);
        if (started.failed()) return 4;
        Child child = static_cast<OperationResult<Child>&&>(started).take_value();
        const OperationResult<ChildEnd> end = child.wait(Duration::seconds(30));
        return exited_with(end, 0) ? 0 : 5;
    }
#if !defined(_WIN32)
    if (mode == "descriptor" && argument_count == 3) {
        const int descriptor = std::atoi(arguments[2]);
        std::printf("%s\n", ::fcntl(descriptor, F_GETFD) == -1 ? "closed" : "open");
        return 0;
    }
    if (mode == "gate" && argument_count == 4) {
        // Writes its process id to <directory>/<index> (by a rename, so the
        // file is whole once it exists), then waits for <directory>/gate (at
        // most 30 s) and ends. Its output is not read.
        const std::string directory = arguments[2];
        const std::string named = directory + "/" + arguments[3];
        const std::string partial = named + ".partial";
        std::FILE* const file = std::fopen(partial.c_str(), "w");
        if (file == nullptr) return 4;
        std::fprintf(file, "%ld\n", static_cast<long>(::getpid()));
        if (std::fclose(file) != 0 || std::rename(partial.c_str(), named.c_str()) != 0) return 5;
        const std::string gate = directory + "/gate";
        for (int round = 0; round < 3000; ++round) {
            if (::access(gate.c_str(), F_OK) == 0) return 0;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        return 3;
    }
    if (mode == "sigpipe") {
        struct sigaction current {};
        (void)::sigaction(SIGPIPE, nullptr, &current);
        std::printf("%s\n", current.sa_handler == SIG_IGN ? "ignored" : "default");
        return 0;
    }
#endif
    return 2;
}

} // namespace

int main(const int argument_count, char** const arguments) {
    if (argument_count >= 2) return child_mode(argument_count, arguments);
    availability();
#if !defined(_WIN32)
    process_lists_outlive_a_run();
#endif
    child_requests();
    child_output_and_status();
    lossless_arguments();
    timeouts_and_kill();
#if !defined(_WIN32)
    children_reset_signals();
    descriptors_not_inherited();
    child_reaped_elsewhere();
    abandoned_children_never_lost();
#endif
    inherited_streams();
#if defined(_WIN32)
    windows_program_resolution();
#endif
    desktop_refusals();
    return stxlib_tests::finish("stxlib children tests");
}
