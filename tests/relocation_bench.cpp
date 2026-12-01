// A benchmark of trivial relocation and [[clang::trivial_abi]] (std:: weak
// spots audit 2026-12-01, item 2; include/stxlib/trivial_relocation.hpp).
// Not a test: it checks only that each workload did its work, and is not
// registered with ctest. The integrator runs it on the M4 in Release and
// records the table in proofs/REPORT.md beside the papers' figure (about
// 3x on growing a vector of owners, P1144).
//
// The "before" column is the same owner wrapped in a type that neither
// declares TrivialRelocation nor is trivial_abi (user-written move and
// destructor, the shape Unique had before), so one binary measures both:
//   grow   push `count` owners into an empty Vector, no reserve (every
//          reallocation relocates the whole vector); best of `repeats`,
//          nanoseconds per push
//   erase  erase the front element of a vector of `count / 64` owners until
//          it is empty (each erase shifts the tail); nanoseconds per erase
//   call   pass an owner by value to a function the optimiser cannot see
//          into, which hands it back; nanoseconds per call
// std::vector<std::unique_ptr<int>> is the reference column for grow and
// erase, and std::unique_ptr<int> for call (on libc++ it is not
// trivial_abi unless the library is built with
// _LIBCPP_ABI_ENABLE_UNIQUE_PTR_TRIVIAL_ABI).
//
//     stxlib_relocation_bench [count] [repeats]     (default 1000000 5)
//
// Compare columns of one run on an idle machine.

#include "stxlib/unique.hpp"
#include "stxlib/vector.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <utility>
#include <vector>

namespace {

using stxlib::usize;

// The owner as it was before item 2: the same fields and moves, but
// nothing declares it relocatable and it is not trivial_abi, so Vector
// moves it element by element and a by-value parameter goes through memory.
class LegacyOwner final {
public:
    LegacyOwner() noexcept = default;
    explicit LegacyOwner(stxlib::Unique<int>&& owner) noexcept : owner_(static_cast<stxlib::Unique<int>&&>(owner)) {}
    LegacyOwner(const LegacyOwner&) = delete;
    LegacyOwner& operator=(const LegacyOwner&) = delete;
    LegacyOwner(LegacyOwner&& other) noexcept : owner_(static_cast<stxlib::Unique<int>&&>(other.owner_)) {}
    LegacyOwner& operator=(LegacyOwner&& other) noexcept {
        owner_ = static_cast<stxlib::Unique<int>&&>(other.owner_);
        return *this;
    }
    ~LegacyOwner() { owner_.reset(); }

    [[nodiscard]] int value() const noexcept { return *owner_; }

private:
    // The user-written move constructor and destructor above make
    // LegacyOwner non-trivial for calls even though Unique is trivial_abi.
    stxlib::Unique<int> owner_{};
};

// A workload that did not do its work: the numbers would be meaningless.
[[noreturn]] void stop() {
    std::fprintf(stderr, "relocation bench: a workload did not complete\n");
    std::exit(1);
}

double seconds_now() {
    const std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();
    const double result = std::chrono::duration<double>(now.time_since_epoch()).count();
    return result;
}

stxlib::Unique<int> make_owner(const int value) {
    stxlib::OperationResult<stxlib::Unique<int>> made = stxlib::Unique<int>::make(value);
    if (made.failed()) stop();
    stxlib::Unique<int> result = static_cast<stxlib::OperationResult<stxlib::Unique<int>>&&>(made).take_value();
    return result;
}

// The by-value calls, kept out of line so the parameter passing is real.
[[gnu::noinline]] stxlib::Unique<int> pass_unique(stxlib::Unique<int> owner) noexcept { return owner; }
[[gnu::noinline]] LegacyOwner pass_legacy(LegacyOwner owner) noexcept { return owner; }
[[gnu::noinline]] std::unique_ptr<int> pass_std(std::unique_ptr<int> owner) noexcept { return owner; }

// ---- grow ------------------------------------------------------------------

struct UniqueElements final {
    using Element = stxlib::Unique<int>;
    static Element make(const int value) { return make_owner(value); }
};

struct LegacyElements final {
    using Element = LegacyOwner;
    static Element make(const int value) {
        LegacyOwner result(make_owner(value));
        return result;
    }
};

template <typename Elements>
double grow_stxlib(const usize count, const usize repeats) {
    using Element = typename Elements::Element;
    double best = 1e30;
    for (usize round = 0; round < repeats; ++round) {
        // The owners are made before the clock starts: only growth is timed.
        std::vector<Element> made;
        made.reserve(count);
        for (usize index = 0; index < count; ++index) made.push_back(Elements::make(static_cast<int>(index)));
        stxlib::Vector<Element> vector;
        const double start = seconds_now();
        for (usize index = 0; index < count; ++index) {
            const stxlib::OperationStatus pushed = vector.push(static_cast<Element&&>(made[index]));
            if (pushed.failed()) stop();
        }
        const double elapsed = seconds_now() - start;
        if (vector.count() != count) stop();
        if (elapsed < best) best = elapsed;
    }
    const double result = best * 1e9 / static_cast<double>(count);
    return result;
}

double grow_std(const usize count, const usize repeats) {
    double best = 1e30;
    for (usize round = 0; round < repeats; ++round) {
        std::vector<std::unique_ptr<int>> made;
        made.reserve(count);
        for (usize index = 0; index < count; ++index) made.push_back(std::make_unique<int>(static_cast<int>(index)));
        std::vector<std::unique_ptr<int>> vector;
        const double start = seconds_now();
        for (usize index = 0; index < count; ++index) vector.push_back(std::move(made[index]));
        const double elapsed = seconds_now() - start;
        if (vector.size() != count) stop();
        if (elapsed < best) best = elapsed;
    }
    const double result = best * 1e9 / static_cast<double>(count);
    return result;
}

// ---- erase -----------------------------------------------------------------

template <typename Elements>
double erase_stxlib(const usize count, const usize repeats) {
    using Element = typename Elements::Element;
    double best = 1e30;
    for (usize round = 0; round < repeats; ++round) {
        stxlib::Vector<Element> vector;
        for (usize index = 0; index < count; ++index) {
            const stxlib::OperationStatus pushed = vector.push(Elements::make(static_cast<int>(index)));
            if (pushed.failed()) stop();
        }
        const double start = seconds_now();
        while (vector.count() != 0) vector.erase(0);
        const double elapsed = seconds_now() - start;
        if (elapsed < best) best = elapsed;
    }
    const double result = best * 1e9 / static_cast<double>(count);
    return result;
}

double erase_std(const usize count, const usize repeats) {
    double best = 1e30;
    for (usize round = 0; round < repeats; ++round) {
        std::vector<std::unique_ptr<int>> vector;
        for (usize index = 0; index < count; ++index) vector.push_back(std::make_unique<int>(static_cast<int>(index)));
        const double start = seconds_now();
        while (!vector.empty()) vector.erase(vector.begin());
        const double elapsed = seconds_now() - start;
        if (elapsed < best) best = elapsed;
    }
    const double result = best * 1e9 / static_cast<double>(count);
    return result;
}

// ---- call ------------------------------------------------------------------

double call_unique(const usize count, const usize repeats) {
    double best = 1e30;
    for (usize round = 0; round < repeats; ++round) {
        stxlib::Unique<int> owner = make_owner(7);
        const double start = seconds_now();
        for (usize index = 0; index < count; ++index) owner = pass_unique(static_cast<stxlib::Unique<int>&&>(owner));
        const double elapsed = seconds_now() - start;
        if (*owner != 7) stop();
        if (elapsed < best) best = elapsed;
    }
    const double result = best * 1e9 / static_cast<double>(count);
    return result;
}

double call_legacy(const usize count, const usize repeats) {
    double best = 1e30;
    for (usize round = 0; round < repeats; ++round) {
        LegacyOwner owner(make_owner(7));
        const double start = seconds_now();
        for (usize index = 0; index < count; ++index) owner = pass_legacy(static_cast<LegacyOwner&&>(owner));
        const double elapsed = seconds_now() - start;
        if (owner.value() != 7) stop();
        if (elapsed < best) best = elapsed;
    }
    const double result = best * 1e9 / static_cast<double>(count);
    return result;
}

double call_std(const usize count, const usize repeats) {
    double best = 1e30;
    for (usize round = 0; round < repeats; ++round) {
        std::unique_ptr<int> owner = std::make_unique<int>(7);
        const double start = seconds_now();
        for (usize index = 0; index < count; ++index) owner = pass_std(std::move(owner));
        const double elapsed = seconds_now() - start;
        if (*owner != 7) stop();
        if (elapsed < best) best = elapsed;
    }
    const double result = best * 1e9 / static_cast<double>(count);
    return result;
}

} // namespace

int main(const int argc, char** const argv) {
    usize count = 1000000;
    usize repeats = 5;
    if (argc >= 2) count = static_cast<usize>(std::strtoul(argv[1], nullptr, 10));
    if (argc >= 3) repeats = static_cast<usize>(std::strtoul(argv[2], nullptr, 10));
    if (count < 64 || repeats == 0) {
        std::fprintf(stderr, "usage: stxlib_relocation_bench [count >= 64] [repeats >= 1]\n");
        return 2;
    }
    const usize erase_count = count / 64;
    std::printf("relocation bench: count %zu, repeats %zu, ns per operation (best)\n", count, repeats);
    std::printf("%-8s %12s %12s %12s\n", "workload", "after", "before", "std");
    std::printf("%-8s %12.2f %12.2f %12.2f\n", "grow", grow_stxlib<UniqueElements>(count, repeats),
                grow_stxlib<LegacyElements>(count, repeats), grow_std(count, repeats));
    std::printf("%-8s %12.2f %12.2f %12.2f\n", "erase", erase_stxlib<UniqueElements>(erase_count, repeats),
                erase_stxlib<LegacyElements>(erase_count, repeats), erase_std(erase_count, repeats));
    std::printf("%-8s %12.2f %12.2f %12.2f\n", "call", call_unique(count, repeats), call_legacy(count, repeats),
                call_std(count, repeats));
    return 0;
}
