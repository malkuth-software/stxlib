// A benchmark of STXlib's public maps beside the standard ones, for the M4
// (owner, 2026-12-01: "the speed measurement"; the hash map is adopted only
// where it beats the ordered map by a stated margin).
//
// Usage: stxlib_map_bench [rounds]   (default 3; the least time of the
// rounds, in nanoseconds an operation).
//
// u64 keys:  HashIndex, OrderedIndex, std::unordered_map<u64, u32>,
//            std::map<u64, u32>.
// Text keys: HashTextIndex, OrderedTextIndex,
//            std::unordered_map<std::string, u32>, std::map<std::string, u32>.
// The text keys are "item/<number>/name" for random numbers, 14 to 22
// bytes: longer than a short-string buffer for some, sharing a prefix.
// For each size: insert every key, find every key in another order, find as
// many absent keys, erase every key. Small sizes are timed over many
// passes. The four maps of a kind must agree on what they found.
//
// Not a test: it checks only that the maps agree.

#include "stxlib/hash_map.hpp"
#include "stxlib/ordered_map.hpp"
#include "stxlib/text.hpp"

#include "../stx_btree/btree_test_support.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <string>
#include <unordered_map>
#include <vector>

namespace {

using stxlib::u32;
using stxlib::u64;
using stxlib::usize;

struct Times final {
    double insert = 0.0;
    double find = 0.0;
    double miss = 0.0;
    double erase = 0.0;
    u64 found = 0;
};

[[nodiscard]] double since(const std::chrono::steady_clock::time_point start) {
    const std::chrono::duration<double, std::nano> elapsed = std::chrono::steady_clock::now() - start;
    return elapsed.count();
}

template <typename Key>
struct Workload final {
    std::vector<Key> keys;
    std::vector<Key> lookups;
    std::vector<Key> absent;
};

[[nodiscard]] Workload<u64> integer_workload(const usize count) {
    Workload<u64> workload;
    const u64 salt = static_cast<u64>(count) * 0x100000001b3ULL;
    for (usize index = 0; index < count; ++index) {
        workload.keys.push_back(stx_btree_tests::SplitMix64::mix(static_cast<u64>(index) ^ salt));
        workload.absent.push_back(stx_btree_tests::SplitMix64::mix(static_cast<u64>(count + index) ^ salt));
    }
    workload.lookups = workload.keys;
    stx_btree_tests::SplitMix64 source(static_cast<u64>(count));
    source.shuffle(workload.lookups);
    return workload;
}

[[nodiscard]] std::string text_of(const u64 number) {
    return "item/" + std::to_string(number % 1000000007ULL) + "/name";
}

[[nodiscard]] Workload<std::string> text_workload(const usize count) {
    Workload<std::string> workload;
    for (usize index = 0; index < count; ++index) {
        // Distinct numbers below the modulus: distinct keys.
        workload.keys.push_back(text_of(static_cast<u64>(index) * 7919 + 1));
        workload.absent.push_back(text_of(static_cast<u64>(index) * 7919 + 2));
    }
    workload.lookups = workload.keys;
    stx_btree_tests::SplitMix64 source(static_cast<u64>(count) + 5);
    source.shuffle(workload.lookups);
    return workload;
}

[[nodiscard]] stxlib::TextView view_of(const std::string& text) {
    const stxlib::OperationResult<stxlib::TextView> validated = stxlib::validate_utf8(text.data(), text.size());
    if (validated.failed()) return stxlib::TextView();
    const stxlib::TextView result = *validated.value();
    return result;
}

[[nodiscard]] u64 argument_of(const u64 key) { return key; }
[[nodiscard]] stxlib::TextView argument_of(const stxlib::TextView key) { return key; }

// One pass over a STXlib index. `Argument` is what its calls take, made
// from the workload's keys before the clock starts.
template <typename Index, typename Argument>
void index_pass(const std::vector<Argument>& keys, const std::vector<Argument>& lookups,
                const std::vector<Argument>& absent, Times& times) {
    Index index;
    const usize count = keys.size();
    std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
    for (usize at = 0; at < count; ++at) {
        times.found += static_cast<u64>(index.insert(argument_of(keys[at])).outcome == stxlib::HashInsertion::inserted);
    }
    times.insert += since(start);
    start = std::chrono::steady_clock::now();
    for (usize at = 0; at < count; ++at) {
        times.found += static_cast<u64>(index.find(argument_of(lookups[at])).found);
    }
    times.find += since(start);
    start = std::chrono::steady_clock::now();
    for (usize at = 0; at < count; ++at) {
        times.found += static_cast<u64>(index.find(argument_of(absent[at])).found);
    }
    times.miss += since(start);
    start = std::chrono::steady_clock::now();
    for (usize at = 0; at < count; ++at) {
        times.found += static_cast<u64>(index.erase(argument_of(lookups[at])).found);
    }
    times.erase += since(start);
}

template <typename Map, typename Key>
void standard_pass(const Workload<Key>& workload, Times& times) {
    Map map;
    const usize count = workload.keys.size();
    std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
    for (usize at = 0; at < count; ++at) {
        times.found += static_cast<u64>(map.emplace(workload.keys[at], static_cast<u32>(at)).second);
    }
    times.insert += since(start);
    start = std::chrono::steady_clock::now();
    for (usize at = 0; at < count; ++at) {
        times.found += static_cast<u64>(map.find(workload.lookups[at]) != map.end());
    }
    times.find += since(start);
    start = std::chrono::steady_clock::now();
    for (usize at = 0; at < count; ++at) {
        times.found += static_cast<u64>(map.find(workload.absent[at]) != map.end());
    }
    times.miss += since(start);
    start = std::chrono::steady_clock::now();
    for (usize at = 0; at < count; ++at) {
        times.found += static_cast<u64>(map.erase(workload.lookups[at]));
    }
    times.erase += since(start);
}

[[nodiscard]] usize passes_for(const usize count) noexcept {
    const usize wanted = 400000 / count;
    return wanted < 1 ? 1 : wanted;
}

void finish(Times& times, const usize count, const usize passes) noexcept {
    const double operations = static_cast<double>(count) * static_cast<double>(passes);
    times.insert /= operations;
    times.find /= operations;
    times.miss /= operations;
    times.erase /= operations;
    times.found /= static_cast<u64>(passes);
}

void keep_least(Times& best, const Times& round, const bool first) noexcept {
    if (first || round.insert < best.insert) best.insert = round.insert;
    if (first || round.find < best.find) best.find = round.find;
    if (first || round.miss < best.miss) best.miss = round.miss;
    if (first || round.erase < best.erase) best.erase = round.erase;
    best.found = round.found;
}

void print_row(const char* const name, const usize count, const Times& times) {
    std::printf("%-32s n=%-8zu insert %7.1f  find %7.1f  miss %7.1f  erase %7.1f  ns/op\n", name, count, times.insert,
                times.find, times.miss, times.erase);
}

template <typename Index, typename Argument>
[[nodiscard]] Times time_index(const std::vector<Argument>& keys, const std::vector<Argument>& lookups,
                               const std::vector<Argument>& absent, const int rounds) {
    Times best;
    const usize passes = passes_for(keys.size());
    for (int round = 0; round < rounds; ++round) {
        Times times;
        for (usize pass = 0; pass < passes; ++pass) {
            index_pass<Index, Argument>(keys, lookups, absent, times);
        }
        finish(times, keys.size(), passes);
        keep_least(best, times, round == 0);
    }
    return best;
}

template <typename Map, typename Key>
[[nodiscard]] Times time_standard(const Workload<Key>& workload, const int rounds) {
    Times best;
    const usize passes = passes_for(workload.keys.size());
    for (int round = 0; round < rounds; ++round) {
        Times times;
        for (usize pass = 0; pass < passes; ++pass) {
            standard_pass<Map, Key>(workload, times);
        }
        finish(times, workload.keys.size(), passes);
        keep_least(best, times, round == 0);
    }
    return best;
}

[[nodiscard]] std::vector<stxlib::TextView> views_of(const std::vector<std::string>& texts) {
    std::vector<stxlib::TextView> views;
    for (usize index = 0; index < texts.size(); ++index) {
        views.push_back(view_of(texts[index]));
    }
    return views;
}

} // namespace

int main(const int argument_count, char** const arguments) {
    int rounds = 3;
    if (argument_count > 1) rounds = std::atoi(arguments[1]);
    if (rounds < 1) rounds = 1;
    const usize sizes[5] = {100, 1000, 10000, 100000, 1000000};
    bool agreed = true;
    for (const usize count : sizes) {
        const Workload<u64> numbers = integer_workload(count);
        const Times hash = time_index<stxlib::HashIndex, u64>(numbers.keys, numbers.lookups, numbers.absent, rounds);
        const Times ordered = time_index<stxlib::OrderedIndex, u64>(numbers.keys, numbers.lookups, numbers.absent, rounds);
        const Times unordered = time_standard<std::unordered_map<u64, u32>, u64>(numbers, rounds);
        const Times tree = time_standard<std::map<u64, u32>, u64>(numbers, rounds);
        print_row("HashIndex", count, hash);
        print_row("OrderedIndex", count, ordered);
        print_row("std::unordered_map<u64>", count, unordered);
        print_row("std::map<u64>", count, tree);
        if (hash.found != ordered.found || hash.found != unordered.found || hash.found != tree.found) agreed = false;

        const Workload<std::string> texts = text_workload(count);
        const std::vector<stxlib::TextView> keys = views_of(texts.keys);
        const std::vector<stxlib::TextView> lookups = views_of(texts.lookups);
        const std::vector<stxlib::TextView> absent = views_of(texts.absent);
        const Times text_hash = time_index<stxlib::HashTextIndex, stxlib::TextView>(keys, lookups, absent, rounds);
        const Times text_ordered = time_index<stxlib::OrderedTextIndex, stxlib::TextView>(keys, lookups, absent, rounds);
        const Times text_unordered = time_standard<std::unordered_map<std::string, u32>, std::string>(texts, rounds);
        const Times text_tree = time_standard<std::map<std::string, u32>, std::string>(texts, rounds);
        print_row("HashTextIndex", count, text_hash);
        print_row("OrderedTextIndex", count, text_ordered);
        print_row("std::unordered_map<std::string>", count, text_unordered);
        print_row("std::map<std::string>", count, text_tree);
        if (text_hash.found != text_ordered.found || text_hash.found != text_unordered.found ||
            text_hash.found != text_tree.found) {
            agreed = false;
        }
        std::printf("\n");
    }
    if (!agreed) std::printf("THE MAPS DISAGREE\n");
    return agreed ? 0 : 1;
}
