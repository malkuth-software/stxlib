#pragma once

// One part of an enumeration, so ctest runs the parts side by side (STXlib CI
// budget, owner 2026-11-29: a run within 30 minutes, no test over a minute).
//
// `--shard K/N` keeps the items whose index is K modulo N; without it a
// program runs every item. The N parts partition the domain: every index
// has exactly one residue modulo N, so the N runs together check every item
// of the enumeration exactly once, and a proof by enumeration holds when all
// N pass. CMakeLists.txt registers the N parts of each sharded test
// (stxlib_add_shards).

#include <cstdlib>
#include <cstring>

namespace stxlib_tests {

struct Shard final {
    unsigned long long index = 0;
    unsigned long long count = 1;

    [[nodiscard]] bool owns(const unsigned long long item) const {
        const bool result = item % count == index;
        return result;
    }
};

// Reads "K/N" (0 <= K < N). False, and the shard unchanged, when the text is
// anything else.
inline bool parse_shard(const char* const text, Shard& shard) {
    char* end = nullptr;
    const unsigned long long index = std::strtoull(text, &end, 10);
    if (end == text || *end != '/') return false;
    const char* const rest = end + 1;
    const unsigned long long count = std::strtoull(rest, &end, 10);
    if (end == rest || *end != '\0' || count == 0 || index >= count) return false;
    shard.index = index;
    shard.count = count;
    return true;
}

// Finds `--shard K/N` among the arguments. False when it is malformed or
// has no value; true (and the whole domain) when it is absent.
inline bool shard_from_arguments(const int count, char** const arguments, Shard& shard) {
    for (int index = 1; index < count; ++index) {
        if (std::strcmp(arguments[index], "--shard") != 0) continue;
        if (index + 1 >= count) return false;
        const bool result = parse_shard(arguments[index + 1], shard);
        return result;
    }
    return true;
}

} // namespace stxlib_tests
