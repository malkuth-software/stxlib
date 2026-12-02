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
//
// The key shapes GUI.Forms and the apps use (map adoption census,
// 2026-12-01), each against the std map that holds them today:
// - dense ids: 1 .. n (control, row and item ids), HashIndex and
//   OrderedIndex against std::unordered_map<u64, u32> and std::map;
// - pointers: the addresses of n separately allocated 48-byte objects
//   (16-byte aligned, low bits zero), HashIndex and OrderedIndex on the
//   address against std::unordered_map<const void*, u32> and std::map;
// - composite: a text and a font (role, size, weight, italic, letter
//   spacing: skia_raster's KeptTextKey), std::unordered_map with that
//   file's hash scheme and std::map with a field-by-field order, against
//   HashTextIndex and OrderedTextIndex on an encoded key (the font's
//   fields as ASCII before the text, so the key stays UTF-8); the encoding
//   is inside the timed loop, as a caller would pay it.
// For each size: insert every key, find every key in another order, find as
// many absent keys, erase every key. Small sizes are timed over many
// passes. The four maps of a kind must agree on what they found.
//
// Not a test: it checks only that the maps agree.

#include "stxlib/hash_map.hpp"
#include "stxlib/memory.hpp"
#include "stxlib/ordered_map.hpp"
#include "stxlib/text.hpp"

#include "../stx_btree/btree_test_support.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <bit>
#include <cstring>
#include <map>
#include <string_view>
#include <tuple>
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

[[nodiscard]] Workload<u64> dense_workload(const usize count) {
    Workload<u64> workload;
    for (usize index = 0; index < count; ++index) {
        workload.keys.push_back(static_cast<u64>(index) + 1);
        workload.absent.push_back(static_cast<u64>(count + index) + 1);
    }
    workload.lookups = workload.keys;
    stx_btree_tests::SplitMix64 source(static_cast<u64>(count) + 11);
    source.shuffle(workload.lookups);
    return workload;
}

// n + n objects of 48 bytes, each its own allocation, kept until the end.
struct PointerKeys final {
    std::vector<void*> blocks;
    Workload<const void*> pointers;
    Workload<u64> numbers;
    PointerKeys() = default;
    PointerKeys(const PointerKeys&) = delete;
    PointerKeys& operator=(const PointerKeys&) = delete;
    PointerKeys(PointerKeys&&) = delete;
    PointerKeys& operator=(PointerKeys&&) = delete;
    ~PointerKeys() {
        for (void* const block : blocks) stxlib::memory::release(block);
    }
};

void pointer_workload(const usize count, PointerKeys& out) {
    for (usize index = 0; index < 2 * count; ++index) {
        void* const block = stxlib::memory::allocate(48, 16);
        if (block == nullptr) {
            std::fprintf(stderr, "map_bench: out of memory for the pointer keys\n");
            std::exit(1);
        }
        out.blocks.push_back(block);
        (index < count ? out.pointers.keys : out.pointers.absent).push_back(block);
    }
    out.pointers.lookups = out.pointers.keys;
    stx_btree_tests::SplitMix64 source(static_cast<u64>(count) + 13);
    source.shuffle(out.pointers.lookups);
    const auto numbers_of = [](const std::vector<const void*>& from, std::vector<u64>& to) {
        for (const void* const pointer : from) to.push_back(static_cast<u64>(reinterpret_cast<std::uintptr_t>(pointer)));
    };
    numbers_of(out.pointers.keys, out.numbers.keys);
    numbers_of(out.pointers.lookups, out.numbers.lookups);
    numbers_of(out.pointers.absent, out.numbers.absent);
}

// skia_raster's KeptTextKey shape: a text and the font it is shaped in.
struct CompositeKey final {
    std::string text;
    u32 role = 0;
    double size = 0.0;
    u32 weight = 0;
    bool italic = false;
    double spacing = 0.0;

    [[nodiscard]] bool operator==(const CompositeKey& other) const noexcept {
        return role == other.role && size == other.size && weight == other.weight && italic == other.italic &&
               spacing == other.spacing && text == other.text;
    }
    [[nodiscard]] bool operator<(const CompositeKey& other) const noexcept {
        return std::tie(role, size, weight, italic, spacing, text) <
               std::tie(other.role, other.size, other.weight, other.italic, other.spacing, other.text);
    }
};

// The hash scheme of skia_raster.cpp's kept_text_hash_value.
struct CompositeHash final {
    [[nodiscard]] usize operator()(const CompositeKey& key) const noexcept {
        u64 hash = static_cast<u64>(std::hash<std::string_view>{}(key.text));
        const u64 multiplier = 0x9E3779B97F4A7C15ULL;
        hash = (hash ^ static_cast<u64>(key.role)) * multiplier;
        hash = (hash ^ std::bit_cast<u64>(key.size + 0.0)) * multiplier;
        hash = (hash ^ static_cast<u64>(key.weight)) * multiplier;
        hash = (hash ^ static_cast<u64>(key.italic ? 1U : 0U)) * multiplier;
        hash = (hash ^ std::bit_cast<u64>(key.spacing + 0.0)) * multiplier;
        return static_cast<usize>(hash ^ (hash >> 32U));
    }
};

[[nodiscard]] Workload<CompositeKey> composite_workload(const usize count) {
    Workload<CompositeKey> workload;
    const double sizes[4] = {11.0, 13.0, 15.5, 22.0};
    for (usize index = 0; index < count; ++index) {
        // A few hundred texts in several fonts, as a cache of shaped labels holds.
        for (int side = 0; side < 2; ++side) {
            const u64 number = static_cast<u64>(index) * 2 + static_cast<u64>(side);
            CompositeKey key;
            key.text = text_of(number / 8 * 7919 + 1);
            key.role = static_cast<u32>(number % 3);
            key.size = sizes[number % 4];
            key.weight = (number % 8) < 4 ? 400U : 700U;
            key.italic = (number % 5) == 0;
            key.spacing = (number % 7) == 0 ? 0.5 : 0.0;
            (side == 0 ? workload.keys : workload.absent).push_back(key);
        }
    }
    workload.lookups = workload.keys;
    stx_btree_tests::SplitMix64 source(static_cast<u64>(count) + 17);
    source.shuffle(workload.lookups);
    return workload;
}

// The composite key as text: its font fields in ASCII, then the text.
void encode_composite(const CompositeKey& key, std::string& out) {
    out.clear();
    char head[64];
    const int written = std::snprintf(head, sizeof head, "%u/%016llx/%u/%u/%016llx|", key.role,
                                      static_cast<unsigned long long>(std::bit_cast<u64>(key.size + 0.0)), key.weight,
                                      key.italic ? 1U : 0U,
                                      static_cast<unsigned long long>(std::bit_cast<u64>(key.spacing + 0.0)));
    out.append(head, static_cast<usize>(written));
    out.append(key.text);
}

// One pass over a STXlib text index with composite keys, encoding each
// key in the timed loop (the workload's texts are ASCII, so the encoded
// key is UTF-8 and is adopted without a second validation).
template <typename Index>
void composite_pass(const Workload<CompositeKey>& workload, Times& times) {
    Index index;
    std::string buffer;
    const auto view = [&buffer](const CompositeKey& key) {
        encode_composite(key, buffer);
        return stxlib::detail::TextViewAccess::adopt_validated(buffer.data(), buffer.size());
    };
    const usize count = workload.keys.size();
    std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
    for (usize at = 0; at < count; ++at) {
        times.found += static_cast<u64>(index.insert(view(workload.keys[at])).outcome == stxlib::HashInsertion::inserted);
    }
    times.insert += since(start);
    start = std::chrono::steady_clock::now();
    for (usize at = 0; at < count; ++at) times.found += static_cast<u64>(index.find(view(workload.lookups[at])).found);
    times.find += since(start);
    start = std::chrono::steady_clock::now();
    for (usize at = 0; at < count; ++at) times.found += static_cast<u64>(index.find(view(workload.absent[at])).found);
    times.miss += since(start);
    start = std::chrono::steady_clock::now();
    for (usize at = 0; at < count; ++at) times.found += static_cast<u64>(index.erase(view(workload.lookups[at])).found);
    times.erase += since(start);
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

template <typename Index>
[[nodiscard]] Times time_composite(const Workload<CompositeKey>& workload, const int rounds) {
    Times best;
    const usize passes = passes_for(workload.keys.size());
    for (int round = 0; round < rounds; ++round) {
        Times times;
        for (usize pass = 0; pass < passes; ++pass) composite_pass<Index>(workload, times);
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

        const Workload<u64> dense = dense_workload(count);
        const Times dense_hash = time_index<stxlib::HashIndex, u64>(dense.keys, dense.lookups, dense.absent, rounds);
        const Times dense_ordered = time_index<stxlib::OrderedIndex, u64>(dense.keys, dense.lookups, dense.absent, rounds);
        const Times dense_unordered = time_standard<std::unordered_map<u64, u32>, u64>(dense, rounds);
        const Times dense_tree = time_standard<std::map<u64, u32>, u64>(dense, rounds);
        print_row("HashIndex dense ids", count, dense_hash);
        print_row("OrderedIndex dense ids", count, dense_ordered);
        print_row("std::unordered_map dense ids", count, dense_unordered);
        print_row("std::map dense ids", count, dense_tree);
        if (dense_hash.found != dense_ordered.found || dense_hash.found != dense_unordered.found ||
            dense_hash.found != dense_tree.found) {
            agreed = false;
        }

        PointerKeys pointers;
        pointer_workload(count, pointers);
        const Workload<u64>& addresses = pointers.numbers;
        const Times pointer_hash =
            time_index<stxlib::HashIndex, u64>(addresses.keys, addresses.lookups, addresses.absent, rounds);
        const Times pointer_ordered =
            time_index<stxlib::OrderedIndex, u64>(addresses.keys, addresses.lookups, addresses.absent, rounds);
        const Times pointer_unordered =
            time_standard<std::unordered_map<const void*, u32>, const void*>(pointers.pointers, rounds);
        const Times pointer_tree = time_standard<std::map<const void*, u32>, const void*>(pointers.pointers, rounds);
        print_row("HashIndex pointers", count, pointer_hash);
        print_row("OrderedIndex pointers", count, pointer_ordered);
        print_row("std::unordered_map pointers", count, pointer_unordered);
        print_row("std::map pointers", count, pointer_tree);
        if (pointer_hash.found != pointer_ordered.found || pointer_hash.found != pointer_unordered.found ||
            pointer_hash.found != pointer_tree.found) {
            agreed = false;
        }

        const Workload<CompositeKey> composite = composite_workload(count);
        const Times composite_hash = time_composite<stxlib::HashTextIndex>(composite, rounds);
        const Times composite_ordered = time_composite<stxlib::OrderedTextIndex>(composite, rounds);
        const Times composite_unordered =
            time_standard<std::unordered_map<CompositeKey, u32, CompositeHash>, CompositeKey>(composite, rounds);
        const Times composite_tree = time_standard<std::map<CompositeKey, u32>, CompositeKey>(composite, rounds);
        print_row("HashTextIndex composite", count, composite_hash);
        print_row("OrderedTextIndex composite", count, composite_ordered);
        print_row("std::unordered_map composite", count, composite_unordered);
        print_row("std::map composite", count, composite_tree);
        if (composite_hash.found != composite_ordered.found || composite_hash.found != composite_unordered.found ||
            composite_hash.found != composite_tree.found) {
            agreed = false;
        }
        std::printf("\n");
    }
    if (!agreed) std::printf("THE MAPS DISAGREE\n");
    return agreed ? 0 : 1;
}
