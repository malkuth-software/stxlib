// stxtest: runs a job's test binaries on the test host (run_list.h;
// appliance/C2_DESIGN.md, "Test host").
//
//   stxtest check <job>              the run list's check only
//   stxtest run <job> [--jobs <n>]   every test, at most n at once (default 1)
//
// The NUC copies a job (binaries, data, run.tsv) into /data/stxtest/<job>
// over SSH as root, runs `stxtest run`, and copies <job>/results/ back. The
// job's folder is given to the test user (uid and gid test_uid, no other
// group) and each test runs as that user, in its own session, with only the
// run list's environment plus HOME and TMPDIR inside the job, stdin from
// /dev/null and stdout and stderr to results/<name>.log. A test past its
// timeout is killed with its whole session (SIGKILL) and counts as timed
// out. Exit 77 is a skip (CTest's SKIP_RETURN_CODE).
//
// Writes results/results.tsv, one line per test in the order they ended:
//   <name> TAB <passed|failed|skipped|timeout|not-started> TAB <exit status or -signal> TAB <ms>
// and prints one line:
//   stxtest passed=<n> failed=<n> skipped=<n> timeout=<n> not-started=<n> ms=<n>
// Exit status: 0 when nothing failed or timed out, 1 otherwise, 2 for a
// usage error or a refused run list (its line on stderr).
//
// System calls: open, read, write, close, mkdir, chown (nftw), fork,
// setsid, dup2, chdir, setgroups, setgid, setuid, execve, kqueue, kevent,
// kill, waitpid, clock_gettime.
//
// The tests are first-party binaries built by the NUC for this board; the
// test user can write only inside the job (the root is read-only, /var and
// /tmp are the system's), and nothing persists but /data/stxtest, which the
// next job's copy replaces.

#include <cerrno>
#include <cinttypes>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <optional>
#include <span>

#include <fcntl.h>
#include <ftw.h>
#include <grp.h>
#include <sys/event.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include "run_list.h"

namespace {

using stxtesthost::LineKind;
using stxtesthost::Outcome;
using stxtesthost::RunLine;

constexpr uid_t test_uid = 29999;
constexpr gid_t test_gid = 29999;
constexpr std::size_t run_list_bytes_max = 1024u * 1024u;
constexpr std::size_t path_bytes_max = 1024;
constexpr std::size_t slots_max = 8;
// Each slot's argument and path strings.
constexpr std::size_t arena_bytes = 16384;

// Large: static storage.
char run_list[run_list_bytes_max];
std::size_t run_list_size = 0;
std::span<const char> names[stxtesthost::entries_max];
char environment_arena[8192];
char* environment[stxtesthost::environment_max + 3u];

struct Slot {
    bool busy;
    pid_t pid;
    bool timed_out;
    std::uint64_t started_ms;
    std::span<const char> name;
    char arena[arena_bytes];
};
Slot slots[slots_max];

struct Tally {
    std::uint32_t counts[5];
};

[[nodiscard]] std::uint64_t now_ms() noexcept {
    timespec now{};
    (void)clock_gettime(CLOCK_MONOTONIC, &now);
    return static_cast<std::uint64_t>(now.tv_sec) * 1000u + static_cast<std::uint64_t>(now.tv_nsec) / 1000000u;
}

// Appends text and a NUL into arena at used; nothing when it does not fit.
[[nodiscard]] char* put(char* arena, std::size_t size, std::size_t& used, std::span<const char> first,
                        std::span<const char> second = std::span<const char>()) noexcept {
    if (used + first.size() + second.size() + 1u > size) {
        return nullptr;
    }
    char* const begin = arena + used;
    std::memcpy(begin, first.data(), first.size());
    if (!second.empty()) {
        std::memcpy(begin + first.size(), second.data(), second.size());
    }
    begin[first.size() + second.size()] = '\0';
    used += first.size() + second.size() + 1u;
    return begin;
}

[[nodiscard]] std::span<const char> text_of(const char* text) noexcept {
    return std::span<const char>(text, std::strlen(text));
}

int give_to_test_user(const char* path, const struct stat* information, int flag, FTW* walk) {
    (void)information;
    (void)flag;
    (void)walk;
    return lchown(path, test_uid, test_gid) == 0 ? 0 : -1;
}

[[nodiscard]] bool read_run_list(const char* job) noexcept {
    char path[path_bytes_max];
    if (std::snprintf(path, sizeof(path), "%s/run.tsv", job) >= static_cast<int>(sizeof(path))) {
        return false;
    }
    const int descriptor = open(path, O_RDONLY | O_CLOEXEC);
    if (descriptor < 0) {
        std::fprintf(stderr, "stxtest: no run list %s errno=%d\n", path, errno);
        return false;
    }
    for (;;) {
        if (run_list_size == sizeof(run_list)) {
            (void)close(descriptor);
            std::fprintf(stderr, "stxtest: run list larger than %zu bytes\n", sizeof(run_list));
            return false;
        }
        // stxc-wait: disk the run list, a regular file on the test host's disk
        const ssize_t got = read(descriptor, run_list + run_list_size, sizeof(run_list) - run_list_size);
        if (got < 0 && errno == EINTR) {
            continue;
        }
        if (got <= 0) {
            break;
        }
        run_list_size += static_cast<std::size_t>(got);
    }
    (void)close(descriptor);
    const std::optional<stxtesthost::RunListRefusal> refusal = stxtesthost::check_run_list(
        std::span<const char>(run_list, run_list_size), std::span<std::span<const char>>(names));
    if (refusal.has_value()) {
        std::fprintf(stderr, "stxtest: run list refused %s line=%u\n",
                     stxtesthost::run_list_error_name((*refusal).error), static_cast<unsigned int>((*refusal).line));
        return false;
    }
    return true;
}

[[nodiscard]] bool build_environment(const char* job) noexcept {
    std::size_t used = 0;
    std::size_t count = 0;
    std::size_t offset = 0;
    std::uint32_t number = 0;
    const std::span<const char> text(run_list, run_list_size);
    for (;;) {
        const std::optional<stxtesthost::TextSpan> line = stxtesthost::next_line(text, offset);
        if (!line.has_value()) {
            break;
        }
        offset = (*line).next;
        number += 1;
        stxtesthost::RunListError error = stxtesthost::RunListError::no_magic;
        const std::optional<RunLine> parsed = stxtesthost::parse_run_line((*line).line, number, error);
        if (parsed.has_value() && (*parsed).kind == LineKind::environment) {
            char* const entry = put(environment_arena, sizeof(environment_arena), used, (*parsed).fields[0]);
            if (entry == nullptr) {
                return false;
            }
            environment[count] = entry;
            count += 1;
        }
    }
    // HOME and TMPDIR: the job's home/ and tmp/.
    char home[path_bytes_max + 16];
    char tmp[path_bytes_max + 16];
    const int home_length = std::snprintf(home, sizeof(home), "HOME=%s/home", job);
    const int tmp_length = std::snprintf(tmp, sizeof(tmp), "TMPDIR=%s/tmp", job);
    if (home_length < 0 || tmp_length < 0 || static_cast<std::size_t>(home_length) >= sizeof(home) ||
        static_cast<std::size_t>(tmp_length) >= sizeof(tmp)) {
        return false;
    }
    char* const home_entry = put(environment_arena, sizeof(environment_arena), used, text_of(home));
    char* const tmp_entry = put(environment_arena, sizeof(environment_arena), used, text_of(tmp));
    if (home_entry == nullptr || tmp_entry == nullptr) {
        return false;
    }
    environment[count] = home_entry;
    environment[count + 1u] = tmp_entry;
    environment[count + 2u] = nullptr;
    return true;
}

// Starts the test in slot; false (the test not started) when it cannot.
[[nodiscard]] bool start(Slot& slot, const char* job, const RunLine& test, int queue) noexcept {
    std::size_t used = 0;
    char* argv[stxtesthost::fields_max];
    const std::span<const char> job_text = text_of(job);
    char* const name = put(slot.arena, sizeof(slot.arena), used, test.fields[0]);
    char* const log = put(slot.arena, sizeof(slot.arena), used, job_text, text_of("/results/"));
    if (name == nullptr || log == nullptr) {
        return false;
    }
    // The log's path: results/<name>.log.
    used -= 1;
    if (put(slot.arena, sizeof(slot.arena), used, test.fields[0], text_of(".log")) == nullptr) {
        return false;
    }
    char* const directory = put(slot.arena, sizeof(slot.arena), used, job_text, text_of("/"));
    if (directory == nullptr) {
        return false;
    }
    used -= 1;
    if (put(slot.arena, sizeof(slot.arena), used, test.fields[2]) == nullptr) {
        return false;
    }
    char* const program = put(slot.arena, sizeof(slot.arena), used, job_text, text_of("/"));
    if (program == nullptr) {
        return false;
    }
    used -= 1;
    if (put(slot.arena, sizeof(slot.arena), used, test.fields[3]) == nullptr) {
        return false;
    }
    argv[0] = program;
    std::size_t count = 1;
    for (std::size_t index = 4; index < test.field_count && count + 1u < stxtesthost::fields_max; index += 1) {
        char* const argument = put(slot.arena, sizeof(slot.arena), used, test.fields[index]);
        if (argument == nullptr) {
            return false;
        }
        argv[count] = argument;
        count += 1;
    }
    argv[count] = nullptr;
    // The child waits on go until the parent watches it: a test that ends
    // at once still has its exit seen.
    int go[2] = {-1, -1};
    if (pipe2(go, O_CLOEXEC) != 0) {
        return false;
    }
    const pid_t pid = fork();
    if (pid < 0) {
        (void)close(go[0]);
        (void)close(go[1]);
        return false;
    }
    if (pid == 0) {
        (void)close(go[1]);
        char byte = 0;
        // stxc-wait: peer the parent writes the go byte or closes its end; either ends the read
        if (read(go[0], &byte, 1) != 1) {
            _exit(126);
        }
        (void)setsid();
        const int null_input = open("/dev/null", O_RDONLY);
        const int output = open(log, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (null_input < 0 || output < 0 || dup2(null_input, 0) < 0 || dup2(output, 1) < 0 || dup2(output, 2) < 0 ||
            chdir(directory) != 0) {
            _exit(126);
        }
        const gid_t groups[1] = {test_gid};
        if (setgroups(1, groups) != 0 || setgid(test_gid) != 0 || setuid(test_uid) != 0) {
            _exit(126);
        }
        (void)execve(program, argv, environment);
        _exit(127);
    }
    slot.busy = true;
    slot.pid = pid;
    slot.timed_out = false;
    slot.started_ms = now_ms();
    slot.name = test.fields[0];
    struct kevent changes[2];
    EV_SET(&changes[0], static_cast<uintptr_t>(pid), EVFILT_PROC, EV_ADD | EV_ONESHOT, NOTE_EXIT, 0, &slot);
    EV_SET(&changes[1], static_cast<uintptr_t>(pid), EVFILT_TIMER, EV_ADD | EV_ONESHOT, NOTE_SECONDS,
           static_cast<intptr_t>(test.timeout_s), &slot);
    (void)close(go[0]);
    if (kevent(queue, changes, 2, nullptr, 0, nullptr) != 0) {
        // Cannot be watched: the child is stopped before it runs (its read
        // of go fails), reaped, and the test counts as not started.
        (void)close(go[1]);
        int status = 0;
        // stxc-wait: peer go's last write end is closed, so the child's read fails and it exits at once (126)
        (void)waitpid(pid, &status, 0);
        slot.busy = false;
        return false;
    }
    const char byte = 1;
    // stxc-wait: peer one byte into the fresh go pipe's empty buffer, which never blocks
    const bool sent = write(go[1], &byte, 1) == 1;
    (void)close(go[1]);
    (void)sent;
    return true;
}

void record(FILE* results, std::span<const char> name, Outcome outcome, int status, std::uint64_t ms,
            Tally& tally) noexcept {
    tally.counts[static_cast<std::size_t>(outcome)] += 1;
    (void)std::fwrite(name.data(), 1, name.size(), results);
    std::fprintf(results, "\t%s\t%d\t%" PRIu64 "\n", stxtesthost::outcome_name(outcome), status, ms);
    (void)std::fflush(results);
}

// Waits for one slot's test to end; records it.
void finish_one(int queue, FILE* results, Tally& tally) noexcept {
    for (;;) {
        struct kevent event{};
        const int got = kevent(queue, nullptr, 0, &event, 1, nullptr);
        if (got < 0 && errno == EINTR) {
            continue;
        }
        if (got != 1) {
            return;
        }
        Slot& slot = *static_cast<Slot*>(event.udata);
        if (!slot.busy || static_cast<pid_t>(event.ident) != slot.pid) {
            continue;
        }
        if (event.filter == EVFILT_TIMER) {
            slot.timed_out = true;
            (void)kill(-slot.pid, SIGKILL);
            continue;
        }
        int status = 0;
        // stxc-wait: peer kevent reported the child's exit (NOTE_EXIT), so the reap returns at once
        (void)waitpid(slot.pid, &status, 0);
        // A test's leftover processes go with its session.
        (void)kill(-slot.pid, SIGKILL);
        struct kevent remove{};
        EV_SET(&remove, static_cast<uintptr_t>(slot.pid), EVFILT_TIMER, EV_DELETE, 0, 0, nullptr);
        (void)kevent(queue, &remove, 1, nullptr, 0, nullptr);
        const int code = WIFEXITED(status) ? WEXITSTATUS(status) : -(WIFSIGNALED(status) ? WTERMSIG(status) : 0);
        const Outcome outcome = slot.timed_out ? Outcome::timed_out
                                : WIFEXITED(status) ? stxtesthost::outcome_of_exit(code)
                                                    : Outcome::failed;
        record(results, slot.name, outcome, code, now_ms() - slot.started_ms, tally);
        slot.busy = false;
        return;
    }
}

[[nodiscard]] int run(const char* job, std::size_t jobs) noexcept {
    char path[path_bytes_max];
    const char* const folders[] = {"results", "home", "tmp"};
    for (const char* const folder : folders) {
        if (std::snprintf(path, sizeof(path), "%s/%s", job, folder) >= static_cast<int>(sizeof(path))) {
            return 2;
        }
        (void)mkdir(path, 0755);
    }
    if (nftw(job, give_to_test_user, 32, FTW_PHYS) != 0) {
        std::fprintf(stderr, "stxtest: cannot give %s to the test user errno=%d\n", job, errno);
        return 2;
    }
    if (!build_environment(job)) {
        std::fprintf(stderr, "stxtest: environment too large\n");
        return 2;
    }
    (void)std::snprintf(path, sizeof(path), "%s/results/results.tsv", job);
    FILE* const results = std::fopen(path, "w");
    const int queue = kqueue();
    if (results == nullptr || queue < 0) {
        std::fprintf(stderr, "stxtest: cannot open results errno=%d\n", errno);
        return 2;
    }
    Tally tally{};
    const std::uint64_t begun = now_ms();
    const std::span<const char> text(run_list, run_list_size);
    std::size_t offset = 0;
    std::uint32_t number = 0;
    std::size_t running = 0;
    for (;;) {
        const std::optional<stxtesthost::TextSpan> line = stxtesthost::next_line(text, offset);
        if (!line.has_value()) {
            break;
        }
        offset = (*line).next;
        number += 1;
        stxtesthost::RunListError error = stxtesthost::RunListError::no_magic;
        const std::optional<RunLine> parsed = stxtesthost::parse_run_line((*line).line, number, error);
        if (!parsed.has_value() || (*parsed).kind != LineKind::test) {
            continue;
        }
        if (running == jobs) {
            finish_one(queue, results, tally);
            running -= 1;
        }
        Slot* free_slot = nullptr;
        for (Slot& slot : slots) {
            if (!slot.busy) {
                free_slot = &slot;
                break;
            }
        }
        if (free_slot == nullptr || !start(*free_slot, job, *parsed, queue)) {
            record(results, (*parsed).fields[0], Outcome::not_started, 0, 0, tally);
            continue;
        }
        running += 1;
    }
    while (running > 0u) {
        finish_one(queue, results, tally);
        running -= 1;
    }
    (void)std::fclose(results);
    std::printf("stxtest passed=%u failed=%u skipped=%u timeout=%u not-started=%u ms=%" PRIu64 "\n",
                tally.counts[0], tally.counts[1], tally.counts[2], tally.counts[3], tally.counts[4],
                now_ms() - begun);
    return tally.counts[1] == 0u && tally.counts[3] == 0u && tally.counts[4] == 0u ? 0 : 1;
}

}  // namespace

int main(int count, char** arguments) {
    if (count < 3) {
        std::fputs("usage: stxtest check <job> | run <job> [--jobs <n>]\n", stderr);
        return 2;
    }
    const char* const job = arguments[2];
    if (job[0] != '/' || std::strlen(job) > path_bytes_max - 64u) {
        std::fputs("stxtest: the job is an absolute path\n", stderr);
        return 2;
    }
    if (!read_run_list(job)) {
        return 2;
    }
    if (std::strcmp(arguments[1], "check") == 0 && count == 3) {
        return 0;
    }
    std::size_t jobs = 1;
    if (count == 5 && std::strcmp(arguments[3], "--jobs") == 0) {
        const int value = std::atoi(arguments[4]);
        jobs = value >= 1 && value <= static_cast<int>(slots_max) ? static_cast<std::size_t>(value) : 0u;
    } else if (count != 3) {
        jobs = 0;
    }
    if (std::strcmp(arguments[1], "run") != 0 || jobs == 0u) {
        std::fputs("usage: stxtest check <job> | run <job> [--jobs <n>]\n", stderr);
        return 2;
    }
    return run(job, jobs);
}
