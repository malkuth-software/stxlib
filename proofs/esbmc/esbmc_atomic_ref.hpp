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
// GenMC's (proofs/genmc), not these harnesses'. Only what region.hpp and
// page.hpp use is here: load and store (the directory cells), and the
// read-modify-writes of the region tables' words (page.hpp TableWord, STXC
// B5). A use of anything else fails to parse, which is the signal to add
// it here. std::launder, which ESBMC's <new> also lacks, is at the end.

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
    Value exchange(const Value value, memory_order order = memory_order_seq_cst) const noexcept {
        static_cast<void>(order);
        const Value result = *object_;
        *object_ = value;
        return result;
    }
    Value fetch_or(const Value bits, memory_order order = memory_order_seq_cst) const noexcept {
        static_cast<void>(order);
        const Value result = *object_;
        *object_ = static_cast<Value>(result | bits);
        return result;
    }
    Value fetch_sub(const Value amount, memory_order order = memory_order_seq_cst) const noexcept {
        static_cast<void>(order);
        const Value result = *object_;
        *object_ = static_cast<Value>(result - amount);
        return result;
    }
    bool compare_exchange_strong(Value& expected, const Value desired,
                                 memory_order order = memory_order_seq_cst) const noexcept {
        static_cast<void>(order);
        if (*object_ != expected) {
            expected = *object_;
            return false;
        }
        *object_ = desired;
        return true;
    }

private:
    Value* object_;
};

// ESBMC 8.6's <new> has no std::launder (region.hpp's header_of uses it):
// for one thread and no optimiser it is the pointer itself.
template <typename Object>
[[nodiscard]] constexpr Object* launder(Object* const pointer) noexcept {
    return pointer;
}

} // namespace std

#endif
