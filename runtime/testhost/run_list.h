// run_list.h: the test host's run list (stxtest, the NUC's
// freebsd-arm64-test and freebsd-x86_64 jobs; appliance/C2_DESIGN.md,
// "Test host").
//
// The NUC writes run.tsv into the job's folder beside the binaries it
// copied (template_harness runner/freebsd-pi/run-list.py, from
// `ctest --show-only=json-v1`). One line per entry, fields separated by a
// tab, no field empty, every byte printable ASCII or space:
//
//   stxtest-run 1                                   the first line
//   env <NAME>=<value>                              every test's environment, in order
//   test <name> <timeout_s> <cwd> <program> [<argument>...]
//
// name: [A-Za-z0-9._-]+, at most name_bytes_max, unique; timeout_s:
// 1..timeout_s_max, no leading zero; cwd and program: relative to the job's
// folder, no ".." part, no leading "/"; arguments as they are. A run list
// breaking any rule is refused whole, with its line. Pure code: no system
// call, no allocation.

#ifndef STXLIB_RUNTIME_TESTHOST_RUN_LIST_H
#define STXLIB_RUNTIME_TESTHOST_RUN_LIST_H

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

namespace stxtesthost {

constexpr std::size_t name_bytes_max = 128;
constexpr std::size_t fields_max = 64;
constexpr std::uint32_t timeout_s_max = 600;
constexpr std::size_t entries_max = 8192;
constexpr std::size_t environment_max = 32;

enum class LineKind : std::uint8_t {
    magic,
    environment,
    test,
};

struct RunLine {
    LineKind kind;
    // The fields after the keyword: env: one ("NAME=value"); test: name,
    // timeout, cwd, program, arguments.
    std::span<const char> fields[fields_max];
    std::size_t field_count;
    // test only.
    std::uint32_t timeout_s;
};

enum class RunListError : std::uint8_t {
    no_magic,
    byte_not_allowed,
    field_empty,
    too_many_fields,
    keyword_unknown,
    environment_malformed,
    name_malformed,
    timeout_malformed,
    path_malformed,
    too_many_entries,
    name_repeated,
};

[[nodiscard]] const char* run_list_error_name(RunListError error) noexcept;

struct RunListRefusal {
    RunListError error;
    std::uint32_t line;
};

// One line (without its LF); line_number 1 must be the magic line.
[[nodiscard]] std::optional<RunLine> parse_run_line(std::span<const char> line, std::uint32_t line_number,
                                                    RunListError& error) noexcept;

// The whole text's check: nothing when it is a run list, else the first
// refusal. names: the caller's workspace, entries_max spans (large:
// static storage); the test names are compared pairwise in it.
[[nodiscard]] std::optional<RunListRefusal> check_run_list(std::span<const char> text,
                                                           std::span<std::span<const char>> names) noexcept;

// The line at offset (the next offset in next); nothing at the end.
struct TextSpan {
    std::span<const char> line;
    std::size_t next;
};
[[nodiscard]] std::optional<TextSpan> next_line(std::span<const char> text, std::size_t offset) noexcept;

// What an exit status means to the run: 0 passed, 77 skipped (the CTest
// SKIP_RETURN_CODE the suites use), anything else failed.
enum class Outcome : std::uint8_t {
    passed,
    failed,
    skipped,
    timed_out,
    not_started,
};
[[nodiscard]] const char* outcome_name(Outcome outcome) noexcept;
[[nodiscard]] Outcome outcome_of_exit(int exit_status) noexcept;

}  // namespace stxtesthost

#endif  // STXLIB_RUNTIME_TESTHOST_RUN_LIST_H
