// test_run_list.cpp: host tests of the test host's run list (run_list.h),
// by class: whatever the NUC's writer or a damaged copy hands the Pi, a
// run list that passes the check never names a path outside the job, a
// timeout out of range, or a name twice.
//
// - Valid lists of every line form are accepted.
// - Every single-byte change (all 256 values) and every truncation of a
//   valid list is refused, or accepted with the invariants intact: each
//   test's cwd and program relative without "..", its name
//   [A-Za-z0-9._-]+ and unique, its timeout 1..timeout_s_max, every byte
//   printable.
// - Exit statuses 0..255 map to passed, skipped (77) or failed.

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <optional>
#include <span>

#include "../run_list.h"

namespace {

using stxtesthost::LineKind;
using stxtesthost::RunLine;

std::size_t checks = 0;
std::size_t failures = 0;

void check(bool condition, const char* test, const char* what) noexcept {
    checks += 1;
    if (!condition) {
        failures += 1;
        std::printf("FAIL %s: %s\n", test, what);
    }
}

// Large: static storage.
std::span<const char> names[stxtesthost::entries_max];

[[nodiscard]] bool path_safe(std::span<const char> path) noexcept {
    if (path.empty() || path[0] == '/') {
        return false;
    }
    std::size_t begin = 0;
    for (std::size_t index = 0; index <= path.size(); index += 1) {
        if (index == path.size() || path[index] == '/') {
            const std::size_t length = index - begin;
            if (length == 0u || (length == 2u && path[begin] == '.' && path[begin + 1u] == '.')) {
                return false;
            }
            begin = index + 1u;
        }
    }
    return true;
}

// The invariants of an accepted list, checked without the parser's helpers.
[[nodiscard]] bool invariants_hold(std::span<const char> text) noexcept {
    for (const char byte : text) {
        if (byte != '\n' && byte != '\t' && (byte < ' ' || byte > '~')) {
            return false;
        }
    }
    std::size_t offset = 0;
    std::uint32_t number = 0;
    std::size_t tests = 0;
    std::span<const char> seen[64];
    for (;;) {
        const std::optional<stxtesthost::TextSpan> line = stxtesthost::next_line(text, offset);
        if (!line.has_value()) {
            break;
        }
        offset = (*line).next;
        number += 1;
        stxtesthost::RunListError error = stxtesthost::RunListError::no_magic;
        const std::optional<RunLine> parsed = stxtesthost::parse_run_line((*line).line, number, error);
        if (!parsed.has_value()) {
            return false;
        }
        if ((*parsed).kind != LineKind::test) {
            continue;
        }
        const std::span<const char> name = (*parsed).fields[0];
        for (const char byte : name) {
            const bool allowed = (byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z') ||
                                 (byte >= '0' && byte <= '9') || byte == '.' || byte == '_' || byte == '-';
            if (!allowed) {
                return false;
            }
        }
        for (std::size_t index = 0; index < tests && index < 64u; index += 1) {
            if (seen[index].size() == name.size() && std::memcmp(seen[index].data(), name.data(), name.size()) == 0) {
                return false;
            }
        }
        if (tests < 64u) {
            seen[tests] = name;
        }
        tests += 1;
        if ((*parsed).timeout_s < 1u || (*parsed).timeout_s > stxtesthost::timeout_s_max ||
            !path_safe((*parsed).fields[2]) || !path_safe((*parsed).fields[3])) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool accepted(std::span<const char> text) noexcept {
    return !stxtesthost::check_run_list(text, std::span<std::span<const char>>(names)).has_value();
}

void test_lists() noexcept {
    const char* const lists[] = {
        "stxtest-run\t1\n",
        "stxtest-run\t1\nenv\tGF_TEST=1\ntest\tsmoke\t60\t.\tbin/smoke\n",
        "stxtest-run\t1\nenv\tLANG=C.UTF-8\nenv\tGUI_FORMS_HEADLESS=1\n"
        "test\tgui.layout_1\t60\tbuild/tests\tbuild/tests/gui_tests\t--gtest_filter=Layout.*\t-v\n"
        "test\tstx-core.atomics\t600\tbuild\tbuild/stx_tests\tatomics\n",
    };
    char buffer[512];
    for (const char* const list : lists) {
        const std::size_t size = std::strlen(list);
        std::memcpy(buffer, list, size);
        const std::span<const char> text(buffer, size);
        check(accepted(text), "lists", "valid list accepted");
        for (std::size_t cut = 0; cut < size; cut += 1) {
            const std::span<const char> shorter(buffer, cut);
            check(!accepted(shorter) || invariants_hold(shorter), "lists", "truncation");
        }
        for (std::size_t position = 0; position < size; position += 1) {
            const char kept = buffer[position];
            for (int value = 0; value < 256; value += 1) {
                buffer[position] = static_cast<char>(value);
                check(!accepted(text) || invariants_hold(text), "lists", "single-byte change");
            }
            buffer[position] = kept;
        }
    }
    const char* const refused[] = {
        "",
        "stxtest-run\t2\n",
        "test\ta\t1\t.\tb\n",
        "stxtest-run\t1\ntest\ta\t0\t.\tb\n",
        "stxtest-run\t1\ntest\ta\t601\t.\tb\n",
        "stxtest-run\t1\ntest\ta\t01\t.\tb\n",
        "stxtest-run\t1\ntest\ta\t1\t/\tb\n",
        "stxtest-run\t1\ntest\ta\t1\t.\t../b\n",
        "stxtest-run\t1\ntest\ta\t1\t.\tb/../../c\n",
        "stxtest-run\t1\ntest\ta\t1\t.\tb//c\n",
        "stxtest-run\t1\ntest\ta\t1\t.\tb\ntest\ta\t1\t.\tc\n",
        "stxtest-run\t1\ntest\ta b\t1\t.\tb\n",
        "stxtest-run\t1\nenv\tlower=1\n",
        "stxtest-run\t1\nenv\tNAME\n",
        "stxtest-run\t1\nrun\ta\n",
        "stxtest-run\t1\ntest\ta\t1\t.\tb\t\n",
    };
    for (const char* const list : refused) {
        check(!accepted(std::span<const char>(list, std::strlen(list))), "refused", list);
    }
}

void test_outcomes() noexcept {
    for (int status = 0; status < 256; status += 1) {
        const stxtesthost::Outcome outcome = stxtesthost::outcome_of_exit(status);
        const stxtesthost::Outcome expected = status == 0    ? stxtesthost::Outcome::passed
                                              : status == 77 ? stxtesthost::Outcome::skipped
                                                             : stxtesthost::Outcome::failed;
        check(outcome == expected, "outcomes", "exit status mapping");
    }
}

}  // namespace

int main() {
    test_lists();
    test_outcomes();
    std::printf("test_run_list: %zu checks, %zu failed\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
