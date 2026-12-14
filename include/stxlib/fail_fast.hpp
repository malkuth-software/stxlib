#pragma once

// Failing fast with a record: the end of a failure that cannot be carried
// as a value (survey S2, owner 2026-11-13, "Record, fail fast": a client
// callback that throws into GUI.Forms is recorded and the process fails
// fast through the fail-fast report).
//
// fail_fast writes the record as one report and ends the process
// abnormally (so the host keeps a crash report or core where it makes
// one). By default the report is STXlib's own line on standard error:
//
//   stxlib: fail fast: <operation>: <kind> [code <n>] [foreign <family> <value>]
//       [type <mangled type>]: <message>
//
// A consumer with its own fail-fast report (GUI.Forms' call_failing_fast)
// installs a reporter once; fail_fast then calls it instead of writing its
// own line, and ends the process when it returns.
//
// The reporter contract (the A2 swap-in, GUI.Forms' contract item 3.2):
// - It runs on the failing thread, with that thread's state intact: the
//   record's shadow record is still readable there.
// - It may call: read_shadow (with record.shadow()), read_shadow_stack,
//   exception_type_for_display (which allocates and frees one block),
//   write_fail_fast_report (below; the reporter's way to write: it takes
//   no lock and flushes no C stream, so it finishes while another thread
//   holds the console's output lock or a C stream's lock, where
//   write_console and write_console_line, which take the one and flush
//   the other, would wait), capture_stack_trace and write_stack_trace
//   (stack_trace.hpp) and describe_address (images.hpp), which allocate
//   nothing in STXlib's code and take no STXlib lock (those headers state
//   what the host's unwinder and loader do beneath them),
//   ErrorRecord's accessors, and plain code of its own that does not
//   throw.
// - It must not open a shadow frame (no gate, no in_shadow_frame), install
//   a reporter, or throw. In a development build (STXLIB_SHADOW) opening a
//   frame from the reporter fails a requirement, which ends the process
//   with STXlib's requirement line.
// - A failure inside the report (a nested fail_fast on the same thread)
//   writes STXlib's own report and ends the process; the reporter is never
//   called again on that thread.
// - Several threads may fail fast at once; each calls the reporter on its
//   own thread.
//
// STXlib's own report, when no reporter is installed, writes the record,
// its frames (kind, numbers, subject and name) and, in a development
// build, the native trace.

#include "stxlib/error.hpp"
#include "stxlib/result.hpp"
#include "stxlib/text_view.hpp"

namespace stxlib {

// `report` runs once per process, on the failing thread, with no STXlib
// lock held. It must return or end the process itself; no longjmp out of
// it (AGENTS.md, early exits).
struct FailFastReporter final {
    void (*report)(void* context, const ErrorRecord& record) noexcept{nullptr};
    void* context{nullptr};
};

// Installs the process's reporter. Once only: a second installation fails
// with already_exists and leaves the first in place; an unbound reporter
// fails with invalid_argument. Install before any thread can fail fast;
// the reporter and its context must stay valid until the process ends.
struct install_fail_fast_reporter_t final {
    [[nodiscard]] OperationStatus operator()(FailFastReporter reporter) const noexcept;
};
inline constexpr install_fail_fast_reporter_t install_fail_fast_reporter{};

// Reports `record` and ends the process abnormally. Allocates nothing.
// The report is written with raw host writes (write(2) on descriptor 2,
// WriteFile on the error handle) and the end raises no handler that could
// wait: SIGABRT at its default action on POSIX hosts, __fastfail on
// Windows (std::abort under Emscripten, which traps).
struct fail_fast_t final {
    [[noreturn]] void operator()(const ErrorRecord& record) const noexcept;
};
inline constexpr fail_fast_t fail_fast{};

// Writes `text` to standard error for a fail-fast report, as STXlib's own
// report does: raw host writes (write(2) on descriptor 2, retried when
// interrupted or partial; WriteFile on the error handle), with no STXlib
// console lock, no C stream flush and no allocation, so it finishes
// whatever lock another thread holds. A whole line passed in one call is
// one host write. A failed write is ignored: the process is ending.
struct write_fail_fast_report_t final {
    void operator()(TextView text) const noexcept;
};
inline constexpr write_fail_fast_report_t write_fail_fast_report{};

// For a site that states it cannot handle a failure (survey D8's
// recommendation: "fail-fast only where a site states it cannot handle
// it"; notes planning/stages/A3-no-exceptions.md, section 1.5): a failure
// goes to fail_fast with its record unchanged, and success passes on. This
// is how such a site is written without exceptions, in place of letting an
// exception escape.

// Ends the process through fail_fast when `status` failed; returns
// otherwise.
struct check_or_fail_fast_t final {
    void operator()(const OperationStatus& status) const noexcept {
        const ErrorRecord* const failure = status.error();
        if (failure != nullptr) fail_fast(*failure);
    }
};
inline constexpr check_or_fail_fast_t check_or_fail_fast{};

// The value of a successful `result`; ends the process through fail_fast
// with the record of a failed one.
struct take_or_fail_fast_t final {
    template <typename Value>
    [[nodiscard]] Value operator()(OperationResult<Value>&& result) const noexcept {
        const ErrorRecord* const failure = result.error();
        if (failure != nullptr) fail_fast(*failure);
        Value value = static_cast<OperationResult<Value>&&>(result).take_value();
        return value;
    }
};
inline constexpr take_or_fail_fast_t take_or_fail_fast{};

} // namespace stxlib
