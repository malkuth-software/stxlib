// A benchmark of stx_hash's table for 64-bit keys (linear_table.hpp) beside
// std::unordered_map and stx_btree's unsync map, for the integrator to run
// on the M4 (owner, 2026-12-01: the hash map is adopted only where it beats
// the ordered map by a stated margin; projects desks/coordinator/roadmap/
// MAPS_DESIGN_2026-12-01.md, Q1).
//
// Usage: stxlib_hash_bench [rounds]   (default 5; the least time of the
// rounds is printed, in nanoseconds an operation).
//
// For each size and each key order (random 64-bit keys; the integers
// 0 .. n - 1): insert every key, find every key (in another random order),
// find as many absent keys, erase every key. The same key and probe arrays
// serve the three maps. A checksum of the found values is printed so the
// lookups cannot be dropped, and must agree across the maps.
//
// Not a test: it checks only that the three maps agree.

#include "algorithms/stx_btree/unsync_map.hpp"
#include "algorithms/stx_hash/linear_table.hpp"

#include "../stx_btree/btree_test_support.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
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
    u64 checksum = 0;
};

[[nodiscard]] double nanoseconds_since(const std::chrono::steady_clock::time_point start, const usize operations) {
    const std::chrono::duration<double, std::nano> elapsed = std::chrono::steady_clock::now() - start;
    return elapsed.count() / static_cast<double>(operations);
}

struct Workload final {
    std::vector<u64> keys;
    std::vector<u64> lookups;
    std::vector<u64> absent;
};

[[nodiscard]] Workload workload_of(const usize count, const bool random_keys) {
    Workload workload;
    // SplitMix64's mix is a bijection, so the random keys are distinct and
    // the absent keys (the next `count` indexes) are none of them.
    const u64 salt = static_cast<u64>(count) * 0x100000001b3ULL;
    for (usize index = 0; index < count; ++index) {
        const u64 rank = static_cast<u64>(index);
        workload.keys.push_back(random_keys ? stx_btree_tests::SplitMix64::mix(rank ^ salt) : rank);
    }
    workload.lookups = workload.keys;
    stx_btree_tests::SplitMix64 source(static_cast<u64>(count));
    source.shuffle(workload.lookups);
    for (usize index = 0; index < count; ++index) {
        const u64 rank = static_cast<u64>(count + index);
        workload.absent.push_back(random_keys ? stx_btree_tests::SplitMix64::mix(rank ^ salt) : rank);
    }
    return workload;
}

template <typename Table>
[[nodiscard]] Times run_table(const Workload& workload, usize& in_overflow) {
    Times times;
    Table table;
    const usize count = workload.keys.size();
    std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
    for (usize index = 0; index < count; ++index) {
        const stxlib::stx_hash::Inserted result = table.insert(workload.keys[index], static_cast<u32>(index));
        times.checksum += static_cast<u64>(result.outcome == stxlib::stx_hash::Insertion::inserted);
    }
    times.insert = nanoseconds_since(start, count);
    in_overflow = table.table().overflow().size();
    start = std::chrono::steady_clock::now();
    for (usize index = 0; index < count; ++index) {
        times.checksum += table.find(workload.lookups[index]).value;
    }
    times.find = nanoseconds_since(start, count);
    start = std::chrono::steady_clock::now();
    for (usize index = 0; index < count; ++index) {
        times.checksum += static_cast<u64>(table.find(workload.absent[index]).found);
    }
    times.miss = nanoseconds_since(start, count);
    start = std::chrono::steady_clock::now();
    for (usize index = 0; index < count; ++index) {
        times.checksum += table.erase(workload.lookups[index]).value;
    }
    times.erase = nanoseconds_since(start, count);
    return times;
}

[[nodiscard]] Times run_standard(const Workload& workload) {
    Times times;
    std::unordered_map<u64, u32> map;
    const usize count = workload.keys.size();
    std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
    for (usize index = 0; index < count; ++index) {
        times.checksum += static_cast<u64>(map.emplace(workload.keys[index], static_cast<u32>(index)).second);
    }
    times.insert = nanoseconds_since(start, count);
    start = std::chrono::steady_clock::now();
    for (usize index = 0; index < count; ++index) {
        times.checksum += (*map.find(workload.lookups[index])).second;
    }
    times.find = nanoseconds_since(start, count);
    start = std::chrono::steady_clock::now();
    for (usize index = 0; index < count; ++index) {
        times.checksum += static_cast<u64>(map.find(workload.absent[index]) != map.end());
    }
    times.miss = nanoseconds_since(start, count);
    start = std::chrono::steady_clock::now();
    for (usize index = 0; index < count; ++index) {
        const std::unordered_map<u64, u32>::iterator found = map.find(workload.lookups[index]);
        times.checksum += (*found).second;
        map.erase(found);
    }
    times.erase = nanoseconds_since(start, count);
    return times;
}

[[nodiscard]] Times run_ordered(const Workload& workload) {
    Times times;
    stxlib::stx_btree::unsync::BBTreeMap<std::uint64_t, std::uint32_t> map;
    const usize count = workload.keys.size();
    std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
    for (usize index = 0; index < count; ++index) {
        const bool inserted =
            map.try_insert(static_cast<std::uint64_t>(workload.keys[index]), static_cast<std::uint32_t>(index));
        times.checksum += static_cast<u64>(inserted);
    }
    times.insert = nanoseconds_since(start, count);
    start = std::chrono::steady_clock::now();
    for (usize index = 0; index < count; ++index) {
        times.checksum += *map.find(static_cast<std::uint64_t>(workload.lookups[index]));
    }
    times.find = nanoseconds_since(start, count);
    start = std::chrono::steady_clock::now();
    for (usize index = 0; index < count; ++index) {
        times.checksum += static_cast<u64>(map.find(static_cast<std::uint64_t>(workload.absent[index])) != nullptr);
    }
    times.miss = nanoseconds_since(start, count);
    start = std::chrono::steady_clock::now();
    for (usize index = 0; index < count; ++index) {
        times.checksum += (*map.remove(static_cast<std::uint64_t>(workload.lookups[index]))).value;
    }
    times.erase = nanoseconds_since(start, count);
    return times;
}

// Small workloads are run many times over, a fresh map each time, so that a
// phase lasts long enough to time: the mean of the passes.
[[nodiscard]] usize passes_for(const usize count) noexcept {
    const usize wanted = 400000 / count;
    return wanted < 1 ? 1 : wanted;
}

void add_times(Times& sum, const Times& pass) noexcept {
    sum.insert += pass.insert;
    sum.find += pass.find;
    sum.miss += pass.miss;
    sum.erase += pass.erase;
    sum.checksum = pass.checksum;
}

void divide_times(Times& sum, const usize passes) noexcept {
    const double by = static_cast<double>(passes);
    sum.insert /= by;
    sum.find /= by;
    sum.miss /= by;
    sum.erase /= by;
}

template <typename Table>
[[nodiscard]] Times repeated(const Workload& workload, usize& in_overflow) {
    Times sum;
    const usize passes = passes_for(workload.keys.size());
    for (usize pass = 0; pass < passes; ++pass) {
        add_times(sum, run_table<Table>(workload, in_overflow));
    }
    divide_times(sum, passes);
    return sum;
}

[[nodiscard]] Times repeated_plain(Times (*const run)(const Workload&), const Workload& workload) {
    Times sum;
    const usize passes = passes_for(workload.keys.size());
    for (usize pass = 0; pass < passes; ++pass) {
        add_times(sum, run(workload));
    }
    divide_times(sum, passes);
    return sum;
}

void keep_least(Times& best, const Times& round, const bool first) {
    if (first || round.insert < best.insert) best.insert = round.insert;
    if (first || round.find < best.find) best.find = round.find;
    if (first || round.miss < best.miss) best.miss = round.miss;
    if (first || round.erase < best.erase) best.erase = round.erase;
    best.checksum = round.checksum;
}

void print_row(const char* const name, const usize count, const char* const order, const Times& times) {
    std::printf("%-14s n=%-8zu %-10s insert %7.1f  find %7.1f  miss %7.1f  erase %7.1f  ns/op\n", name, count, order,
                times.insert, times.find, times.miss, times.erase);
}

} // namespace

int main(const int argument_count, char** const arguments) {
    int rounds = 5;
    if (argument_count > 1) rounds = std::atoi(arguments[1]);
    if (rounds < 1) rounds = 1;
    const usize sizes[6] = {100, 1000, 10000, 100000, 1000000, 4000000};
    // (Sizes below 400,000 are timed over several passes: passes_for.)
    bool agreed = true;
    for (const usize count : sizes) {
        for (int order = 0; order < 2; ++order) {
            const bool random_keys = order == 0;
            const char* const order_name = random_keys ? "random" : "sequential";
            const Workload workload = workload_of(count, random_keys);
            Times table;
            Times table5;
            Times table4;
            usize in_overflow5 = 0;
            usize in_overflow4 = 0;
            Times standard;
            Times ordered;
            usize in_overflow = 0;
            for (int round = 0; round < rounds; ++round) {
                keep_least(table, repeated<stxlib::stx_hash::IntegerTable<10, 6, 2>>(workload, in_overflow), round == 0);
                keep_least(table5, repeated<stxlib::stx_hash::IntegerTable<10, 5, 2>>(workload, in_overflow5), round == 0);
                keep_least(table4, repeated<stxlib::stx_hash::IntegerTable<10, 4, 2>>(workload, in_overflow4), round == 0);
                keep_least(standard, repeated_plain(&run_standard, workload), round == 0);
                keep_least(ordered, repeated_plain(&run_ordered, workload), round == 0);
            }
            print_row("stx_hash/6", count, order_name, table);
            print_row("stx_hash/5", count, order_name, table5);
            print_row("stx_hash/4", count, order_name, table4);
            print_row("unordered_map", count, order_name, standard);
            print_row("stx_btree", count, order_name, ordered);
            std::printf("               in the overflow map after the inserts, load 6, 5, 4: %.2f%% %.2f%% %.2f%%\n",
                        100.0 * static_cast<double>(in_overflow) / static_cast<double>(count),
                        100.0 * static_cast<double>(in_overflow5) / static_cast<double>(count),
                        100.0 * static_cast<double>(in_overflow4) / static_cast<double>(count));
            if (table.checksum != standard.checksum || table.checksum != ordered.checksum || table.checksum != table5.checksum ||
                table.checksum != table4.checksum) {
                agreed = false;
                std::printf("               CHECKSUMS DIFFER: %llu %llu %llu\n", table.checksum, standard.checksum,
                            ordered.checksum);
            }
        }
    }
    return agreed ? 0 : 1;
}
