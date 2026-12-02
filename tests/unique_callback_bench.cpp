// A benchmark of UniqueCallback (include/stxlib/unique_callback.hpp) beside
// std::function and CallbackTarget (callback.hpp). Not a test: it checks
// nothing and is not registered with ctest. For the integrator to run on
// the M4 (projects roadmap STD_INHOUSE_PLAN_2026-12-01, item 1).
//
// Each workload is run `repeats` times and the best time is reported, in
// nanoseconds per operation. The targets are named functors of 16, 24 and
// 48 bytes (the census's commonest sizes, the size libc++'s std::function
// sends to the heap, and one past UniqueCallback's buffer):
//   call       call one target `iterations` times through a reference the
//              optimizer cannot see through
//   construct  make a callback from a target and destroy it
//   move       move a callback into another and back
// CallbackTarget owns nothing, so it appears only for the 16-byte target
// (its context is a pointer to that target) and has no move column of its
// own (a move is a copy of two words).
//
// The numbers depend on the machine and its load: compare columns of one
// run, or runs made back to back on an idle machine.

#include "stxlib/boundary.hpp"

#include <chrono>
#include <cstdio>
#include <functional>

namespace {

using stxlib::usize;

constexpr int repeats = 7;
constexpr long long iterations = 10'000'000;

[[nodiscard]] double seconds_now() {
    const std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();
    const double result = std::chrono::duration<double>(now.time_since_epoch()).count();
    return result;
}

volatile long long sink = 0;

struct Adder16 final {
    long long total;
    long long step;

    long long operator()(const long long argument) noexcept {
        total = total + step + argument;
        return total;
    }
};

struct Adder24 final {
    long long total;
    long long step;
    long long spare;

    long long operator()(const long long argument) noexcept {
        total = total + step + argument + spare;
        return total;
    }
};

struct Adder48 final {
    long long total;
    long long step;
    long long spare[4];

    long long operator()(const long long argument) noexcept {
        total = total + step + argument + spare[3];
        return total;
    }
};

using Owned = stxlib::UniqueCallback<long long(long long)>;
using Standard = std::function<long long(long long)>;
using Borrowed = stxlib::CallbackTarget<long long(long long)>;

long long call_adder16(void* const context, const long long argument) {
    Adder16* const adder = static_cast<Adder16*>(context);
    const long long result = (*adder)(argument);
    return result;
}

// The call loops, out of line so that the target is not inlined into them.
[[gnu::noinline]] long long call_owned(Owned& callback) {
    long long total = 0;
    for (long long index = 0; index < iterations; ++index) total = total + callback(index);
    return total;
}

[[gnu::noinline]] long long call_standard(Standard& callback) {
    long long total = 0;
    for (long long index = 0; index < iterations; ++index) total = total + callback(index);
    return total;
}

[[gnu::noinline]] long long call_borrowed(const Borrowed& callback) {
    long long total = 0;
    const Borrowed::Function function = callback.function();
    for (long long index = 0; index < iterations; ++index) total = total + function(callback.context(), index);
    return total;
}

template <typename Target>
[[gnu::noinline]] long long construct_owned(const Target& prototype) {
    long long total = 0;
    for (long long index = 0; index < iterations; ++index) {
        Target target = prototype;
        stxlib::OperationResult<Owned> made = Owned::make(static_cast<Target&&>(target));
        Owned callback = static_cast<stxlib::OperationResult<Owned>&&>(made).take_value();
        total = total + (callback.present() ? 1 : 0);
    }
    return total;
}

template <typename Target>
[[gnu::noinline]] long long construct_standard(const Target& prototype) {
    long long total = 0;
    for (long long index = 0; index < iterations; ++index) {
        Target target = prototype;
        Standard callback(static_cast<Target&&>(target));
        total = total + (callback ? 1 : 0);
    }
    return total;
}

[[gnu::noinline]] long long construct_borrowed(Adder16& adder) {
    long long total = 0;
    for (long long index = 0; index < iterations; ++index) {
        const Borrowed callback = Borrowed::bind(&call_adder16, &adder);
        total = total + (callback.bound() ? 1 : 0);
    }
    return total;
}

[[gnu::noinline]] long long move_owned(Owned& callback) {
    long long total = 0;
    for (long long index = 0; index < iterations; ++index) {
        Owned other(static_cast<Owned&&>(callback));
        callback = static_cast<Owned&&>(other);
        total = total + (callback.present() ? 1 : 0);
    }
    return total;
}

[[gnu::noinline]] long long move_standard(Standard& callback) {
    long long total = 0;
    for (long long index = 0; index < iterations; ++index) {
        Standard other(static_cast<Standard&&>(callback));
        callback = static_cast<Standard&&>(other);
        total = total + (callback ? 1 : 0);
    }
    return total;
}

// A workload: a named functor that runs once and returns a checksum.
template <typename Workload>
double best_nanoseconds(Workload& workload) {
    double best = 1e30;
    for (int repeat = 0; repeat < repeats; ++repeat) {
        const double start = seconds_now();
        sink = sink + workload();
        const double elapsed = seconds_now() - start;
        if (elapsed < best) best = elapsed;
    }
    const double result = best * 1e9 / static_cast<double>(iterations);
    return result;
}

struct CallOwned final {
    Owned* callback;
    long long operator()() const { return call_owned(*callback); }
};
struct CallStandard final {
    Standard* callback;
    long long operator()() const { return call_standard(*callback); }
};
struct CallBorrowed final {
    const Borrowed* callback;
    long long operator()() const { return call_borrowed(*callback); }
};
template <typename Target>
struct ConstructOwned final {
    Target prototype;
    long long operator()() const { return construct_owned(prototype); }
};
template <typename Target>
struct ConstructStandard final {
    Target prototype;
    long long operator()() const { return construct_standard(prototype); }
};
struct ConstructBorrowed final {
    Adder16* adder;
    long long operator()() const { return construct_borrowed(*adder); }
};
struct MoveOwned final {
    Owned* callback;
    long long operator()() const { return move_owned(*callback); }
};
struct MoveStandard final {
    Standard* callback;
    long long operator()() const { return move_standard(*callback); }
};

template <typename Target>
void run_size(const char* const label, const Target& prototype, Adder16* const borrowed_target) {
    Target owned_target = prototype;
    stxlib::OperationResult<Owned> made = Owned::make(static_cast<Target&&>(owned_target));
    Owned owned = static_cast<stxlib::OperationResult<Owned>&&>(made).take_value();
    Standard standard(prototype);

    CallOwned call_owned_workload{&owned};
    CallStandard call_standard_workload{&standard};
    ConstructOwned<Target> construct_owned_workload{prototype};
    ConstructStandard<Target> construct_standard_workload{prototype};
    MoveOwned move_owned_workload{&owned};
    MoveStandard move_standard_workload{&standard};

    const double owned_call = best_nanoseconds(call_owned_workload);
    const double standard_call = best_nanoseconds(call_standard_workload);
    const double owned_construct = best_nanoseconds(construct_owned_workload);
    const double standard_construct = best_nanoseconds(construct_standard_workload);
    const double owned_move = best_nanoseconds(move_owned_workload);
    const double standard_move = best_nanoseconds(move_standard_workload);
    std::printf("%-10s %-9s %10.3f %10.3f", label, "call", owned_call, standard_call);
    if (borrowed_target != nullptr) {
        const Borrowed borrowed = Borrowed::bind(&call_adder16, borrowed_target);
        CallBorrowed call_borrowed_workload{&borrowed};
        std::printf(" %10.3f", best_nanoseconds(call_borrowed_workload));
    }
    std::printf("\n%-10s %-9s %10.3f %10.3f", label, "construct", owned_construct, standard_construct);
    if (borrowed_target != nullptr) {
        ConstructBorrowed construct_borrowed_workload{borrowed_target};
        std::printf(" %10.3f", best_nanoseconds(construct_borrowed_workload));
    }
    std::printf("\n%-10s %-9s %10.3f %10.3f\n", label, "move", owned_move, standard_move);
}

} // namespace

int main() {
    std::printf("ns per operation, best of %d runs of %lld\n", repeats, iterations);
    std::printf("%-10s %-9s %10s %10s %10s\n", "target", "workload", "Unique", "std", "Target");
    std::printf("UniqueCallback inline for 16: %d, 24: %d, 48: %d; sizeof %zu, std::function %zu\n",
                Owned::stores_inline<Adder16> ? 1 : 0, Owned::stores_inline<Adder24> ? 1 : 0,
                Owned::stores_inline<Adder48> ? 1 : 0, sizeof(Owned), sizeof(Standard));
    Adder16 borrowed_target{0, 1};
    run_size("16 bytes", Adder16{0, 1}, &borrowed_target);
    run_size("24 bytes", Adder24{0, 1, 0}, nullptr);
    run_size("48 bytes", Adder48{0, 1, {0, 0, 0, 0}}, nullptr);
    std::printf("checksum %lld\n", static_cast<long long>(sink));
    return 0;
}
