// The guarded copy of stxlib::Optional (include/stxlib/optional.hpp,
// "Guarded copy"; decision 2026-11-28-optional-guarded-copy).
//
// Optional hands the copy of a Value whose copy may throw to these two
// functions as a function pointer, so the header is the same in every
// translation unit and the one exception-dependent part is compiled once,
// here. With STXLIB_EXCEPTIONS ON (the default) this file is compiled with
// exceptions (CMakeLists.txt, STXLIB_EXCEPTION_RECORDER) and the gates
// catch: optional_guarded_copy fails fast with the gate's record, and
// optional_guarded_clone returns it. With STXLIB_EXCEPTIONS OFF it is
// compiled without, the gates are direct calls, and nothing can throw: an
// allocation the copy cannot have fails fast in the allocator, the same
// outcome for the copy, and the clone has nothing to report.

#include "stxlib/optional.hpp"

#include "stxlib/gate.hpp"

namespace stxlib::detail {

namespace {

// The gates' target: the copy, as Optional handed it over. A named functor
// (house style: no lambdas).
struct GuardedCopyCall final {
    OptionalCopy copy;
    void* target;
    const void* source;

    void operator()() const { copy(target, source); }
};

} // namespace

void optional_guarded_copy(const OptionalCopy copy, void* const target, const void* const source) noexcept {
    GuardedCopyCall call{copy, target, source};
    invoke_callback("stxlib.optional.copy", call);
}

OperationStatus optional_guarded_clone(const OptionalCopy copy, void* const target, const void* const source) noexcept {
    GuardedCopyCall call{copy, target, source};
    const OperationStatus status = call_as_result("stxlib.optional.clone", call);
    return status;
}

} // namespace stxlib::detail
