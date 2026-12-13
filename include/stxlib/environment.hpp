#pragma once

// The process environment (Capability::environment): named UTF-8 values
// inherited from the parent and passed to child processes. Ported from
// stx_auxlib's include/stx_auxlib/environment.hpp at b6e330a.
//
// Settled platform differences:
// - Names are limited to the portable set: an ASCII letter or '_', then
//   letters, digits and '_'. Other names are refused, so a name means the
//   same on every host. Hosts still differ in case: Windows treats "Path"
//   and "PATH" as one variable, POSIX hosts as two; use upper-case names.
// - Values are UTF-8 on every host. Windows reads and writes the wide
//   Win32 environment block, not the C runtime's ANSI copy (which getenv
//   reads and which child processes do not inherit).
// - The host's getenv and setenv race when called concurrently; these
//   functions serialize with one another, in every module (the lock is in
//   stxlib_state). Code that still calls the host's functions directly is
//   not covered.

#include "stxlib/result.hpp"
#include "stxlib/text.hpp"
#include "stxlib/text_view.hpp"
#include "stxlib/types.hpp"

namespace stxlib {

// Bounds every value read or written, in bytes; Windows allows at most
// 32,767 UTF-16 code units.
inline constexpr usize maximum_environment_bytes = 32767;

struct is_portable_variable_name_t final {
    [[nodiscard]] bool operator()(TextView name) const noexcept;
};
inline constexpr is_portable_variable_name_t is_portable_variable_name{};

// The variable's value. Failures: invalid_argument with
// HostCode::invalid_name; not_found when it is not set; limit_exceeded with
// HostCode::too_long for a value of more than `limit` bytes (refused before
// copying); invalid_argument with HostCode::invalid_text when the host's
// value is not UTF-8; out_of_memory. The value is a string of its own,
// bounded by `limit` (house style §6, audit A, X10): variables are read
// rarely, never on a hot path.
struct read_variable_t final {
    [[nodiscard]] OperationResult<Utf8String> operator()(TextView name, usize limit) const noexcept;
};
inline constexpr read_variable_t read_variable{};
// Sets the variable, replacing any value it had. Failures: invalid_name;
// limit_exceeded (more than maximum_environment_bytes); invalid_argument
// with HostCode::invalid_value for a value containing NUL; foreign_failure
// when the host refuses.
struct set_variable_t final {
    [[nodiscard]] OperationStatus operator()(TextView name, TextView value) const noexcept;
};
inline constexpr set_variable_t set_variable{};
// Removes the variable; succeeds when it was not set.
struct remove_variable_t final {
    [[nodiscard]] OperationStatus operator()(TextView name) const noexcept;
};
inline constexpr remove_variable_t remove_variable{};
//
// Each of the three also fails with interrupted, having read or changed
// nothing, when the process is ending on Windows (ExitProcess has stopped
// the other threads) and another thread holds the environment lock.

} // namespace stxlib
