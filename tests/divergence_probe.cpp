// The optimisation divergence job's own probe (tools/divergence/
// divergence_builds.py, docs/dev/divergence_builds.md). Built only with
// STXLIB_DIVERGENCE_PROBE, in each of the job's three trees, and run before
// the real oracle to show that the comparison sees the two classes it must
// tell apart:
//
//   stxlib_divergence_probe                    prints only `clean.*` lines,
//                                              the same in every build;
//   stxlib_divergence_probe --seed-uninitialised
//                                              adds a line that reads a local
//                                              no path wrote: zero in build A
//                                              (-ftrivial-auto-var-init=zero),
//                                              the pattern in B and C;
//   stxlib_divergence_probe --seed-address     adds a line that prints a heap
//                                              address, which differs between
//                                              two runs of one build under
//                                              address randomisation.
//
// Output lines are `<key>` TAB `<value>`, the comparator's keyed form.
// The seeded reads are deliberate; nothing else in STXlib may copy them.

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {

// Kept out of line so the optimiser cannot see that the bytes were never
// written and fold the read away. Not a pointer to const, so the compiler
// takes the call as one that may write them (no uninitialised-argument
// warning).
[[gnu::noinline]] std::uint64_t read_word(unsigned char* const bytes) {
    std::uint64_t word = 0;
    std::memcpy(&word, bytes, sizeof(word));
    return word;
}

// Reads eight bytes of a local array no path writes. Undefined in the
// language; under -ftrivial-auto-var-init the bytes are zero or the
// pattern, by the build.
[[gnu::noinline]] std::uint64_t uninitialised_word() {
    unsigned char bytes[8]; // NOLINT(cppcoreguidelines-init-variables): the seeded read
    const std::uint64_t word = read_word(bytes);
    return word;
}

// A value every build must compute alike: wrapping unsigned arithmetic and
// exact floating point only.
std::uint64_t clean_sum() {
    std::uint64_t state = 0x9E3779B97F4A7C15ULL;
    std::uint64_t sum = 0;
    for (unsigned index = 0; index < 4096U; ++index) {
        state = state * 6364136223846793005ULL + 1442695040888963407ULL;
        sum = sum ^ (state >> 17U);
    }
    return sum;
}

double clean_real() {
    double total = 0.0;
    for (unsigned index = 1; index <= 1000U; ++index) total = total + 1.0 / static_cast<double>(index);
    return total;
}

} // namespace

int main(const int argument_count, char** const arguments) {
    bool uninitialised = false;
    bool address = false;
    for (int index = 1; index < argument_count; ++index) {
        if (std::strcmp(arguments[index], "--seed-uninitialised") == 0) {
            uninitialised = true;
        } else if (std::strcmp(arguments[index], "--seed-address") == 0) {
            address = true;
        } else {
            std::fprintf(stderr, "usage: stxlib_divergence_probe [--seed-uninitialised] [--seed-address]\n");
            return 2;
        }
    }
    std::printf("clean.sum\t%016llx\n", static_cast<unsigned long long>(clean_sum()));
    std::printf("clean.real\t%.17g\n", clean_real());
    if (uninitialised) {
        std::printf("seeded.uninitialised\t%016llx\n", static_cast<unsigned long long>(uninitialised_word()));
    }
    if (address) {
        void* const block = std::malloc(64);
        if (block == nullptr) return 1;
        std::printf("seeded.address\t%p\n", block);
        std::free(block);
    }
    return 0;
}
