#pragma once

// Proof-only: std::atomic_ref for ESBMC, whose C++ atomics model (ESBMC 8.6)
// has no atomic_ref. Included by the ESBMC harnesses before the library's
// headers; empty unless STXLIB_PROOF_ESBMC is defined (the harness
// commands pass -DSTXLIB_PROOF_ESBMC; ESBMC 8.6 does not predefine
// __ESBMC__ for C++). Never included by a build.
//
// The harnesses that include region.hpp are single-threaded (the
// arithmetic of proofs/esbmc/stx_minmallocpp.cpp), so the operations are
// plain reads and writes of the referenced object: the same values a
// lock-free atomic_ref gives on one thread. Weak-memory behaviour is
// GenMC's (proofs/genmc), not these harnesses'. Only what region.hpp uses
// is here: load and store with an explicit order. A use of anything else
// fails to parse, which is the signal to add it here.

#if defined(STXLIB_PROOF_ESBMC)

#include <atomic>

namespace std {

template <typename Value>
class atomic_ref {
public:
    explicit atomic_ref(Value& object) noexcept : object_(&object) {}
    atomic_ref(const atomic_ref&) noexcept = default;
    atomic_ref& operator=(const atomic_ref&) = delete;

    [[nodiscard]] Value load(memory_order order = memory_order_seq_cst) const noexcept {
        static_cast<void>(order);
        const Value result = *object_;
        return result;
    }
    void store(const Value value, memory_order order = memory_order_seq_cst) const noexcept {
        static_cast<void>(order);
        *object_ = value;
    }

private:
    Value* object_;
};

} // namespace std

#endif
