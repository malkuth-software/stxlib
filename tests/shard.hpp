#pragma once

// One part of an enumeration, so ctest runs the parts side by side (STXlib CI
// budget, owner 2026-11-29: a run within 30 minutes, no test over a minute).
//
// `--shard K/N` keeps the items whose index is K modulo N; without it a
// program runs every item. The N parts partition the domain: every index
// has exactly one residue modulo N, so the N runs together check every item
// of the enumeration exactly once, and a proof by enumeration holds when all
// N pass. CMakeLists.txt registers the N parts of each sharded test
// (stxlib_add_shards, stxlib_add_sanitizer_shards).
//
// A check over all the items together (a count, a share of exact results)
// is computed by a collect step (stxlib#16, 2026-12-02): a sharded run given
// `--tally PREFIX` writes its sums to PREFIX.K, and a run with
// `--collect N --tally PREFIX` reads the N files, combines them and makes
// the aggregate checks on the whole, as an unsharded run makes them on its
// own sums. A check that holds item by item (a largest error, a failure)
// stays in each shard.

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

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

// A run's sharding and its part in the collect step.
struct ShardedRun final {
    Shard shard{};
    // `--tally PREFIX`: where a shard writes its tallies (PREFIX.K) and the
    // collect step reads them; null without it.
    const char* tally = nullptr;
    // `--collect N`: this run reads the N shards' tallies and makes the
    // aggregate checks instead of running a part (shard.count is N).
    bool collect = false;
    // `--prepare`: this run computes what every part would otherwise
    // compute for itself (a reference the parts compare with) and writes it
    // beside the tallies (PREFIX.<name>), once, before the parts (a ctest
    // fixture, stxlib_add_sanitizer_shards' PREPARE).
    bool prepare = false;
};

// Finds `--shard K/N`, `--tally PREFIX`, `--collect N` and `--prepare`.
// False when one is malformed or has no value, when `--collect` or
// `--prepare` comes with `--shard` or without `--tally`, or both come.
inline bool sharded_run_from_arguments(const int count, char** const arguments, ShardedRun& run) {
    if (!shard_from_arguments(count, arguments, run.shard)) return false;
    bool sharded = false;
    for (int index = 1; index < count; ++index) {
        const bool tally = std::strcmp(arguments[index], "--tally") == 0;
        const bool collect = std::strcmp(arguments[index], "--collect") == 0;
        sharded = sharded || std::strcmp(arguments[index], "--shard") == 0;
        run.prepare = run.prepare || std::strcmp(arguments[index], "--prepare") == 0;
        if (!tally && !collect) continue;
        if (index + 1 >= count) return false;
        if (tally) run.tally = arguments[index + 1];
        if (collect) {
            char* end = nullptr;
            const unsigned long long shards = std::strtoull(arguments[index + 1], &end, 10);
            if (end == arguments[index + 1] || *end != '\0' || shards == 0) return false;
            run.shard = Shard{0, shards};
            run.collect = true;
        }
    }
    const bool alone = !sharded && run.tally != nullptr;
    const bool result = (!run.collect || alone) && (!run.prepare || alone) && !(run.collect && run.prepare);
    return result;
}

// Whether an argument is one of the sharding options or its value, for
// programs that read the rest positionally (`--prepare`, which takes no
// value, is skipped by the program that accepts it).
inline bool is_sharding_option(const char* const argument) {
    const bool result = std::strcmp(argument, "--shard") == 0 || std::strcmp(argument, "--tally") == 0 ||
                        std::strcmp(argument, "--collect") == 0;
    return result;
}

inline bool is_sharding_argument(const int count, char** const arguments, const int index) {
    const bool option = index >= 1 && index < count && is_sharding_option(arguments[index]);
    const bool value = index >= 2 && index - 1 < count && is_sharding_option(arguments[index - 1]);
    const bool result = option || value;
    return result;
}

// Named counts a run sums over its items: each is added up over the shards
// or, for a maximum, the largest taken.
class Tallies final {
public:
    void add(const std::string& name, const unsigned long long amount) { combine(name, amount, false); }
    void maximum(const std::string& name, const unsigned long long amount) { combine(name, amount, true); }

    [[nodiscard]] unsigned long long value(const std::string& name) const {
        for (const Entry& entry : entries) {
            if (entry.name == name) return entry.value;
        }
        return 0;
    }

    [[nodiscard]] std::vector<std::string> names() const {
        std::vector<std::string> result{};
        for (const Entry& entry : entries) result.push_back(entry.name);
        return result;
    }

    // One line a tally: "sum NAME VALUE" or "max NAME VALUE".
    [[nodiscard]] bool write(const std::string& path) const {
        std::FILE* const file = std::fopen(path.c_str(), "w");
        if (file == nullptr) return false;
        bool written = true;
        for (const Entry& entry : entries) {
            written = std::fprintf(file, "%s %s %llu\n", entry.largest ? "max" : "sum", entry.name.c_str(), entry.value) > 0 && written;
        }
        const bool closed = std::fclose(file) == 0;
        return written && closed;
    }

    // Combines a file write() made into these tallies.
    [[nodiscard]] bool merge(const std::string& path) {
        std::FILE* const file = std::fopen(path.c_str(), "r");
        if (file == nullptr) return false;
        char kind[8]{};
        char name[256]{};
        unsigned long long number = 0;
        bool read = true;
        for (;;) {
            const int fields = std::fscanf(file, "%7s %255s %llu", kind, name, &number);
            if (fields == EOF) break;
            if (fields != 3 || (std::strcmp(kind, "sum") != 0 && std::strcmp(kind, "max") != 0)) {
                read = false;
                break;
            }
            combine(name, number, std::strcmp(kind, "max") == 0);
        }
        static_cast<void>(std::fclose(file));
        return read;
    }

private:
    struct Entry final {
        std::string name;
        unsigned long long value = 0;
        bool largest = false;
    };

    void combine(const std::string& name, const unsigned long long amount, const bool largest) {
        for (Entry& entry : entries) {
            if (entry.name != name) continue;
            entry.value = largest ? (amount > entry.value ? amount : entry.value) : entry.value + amount;
            return;
        }
        entries.push_back(Entry{name, amount, largest});
    }

    std::vector<Entry> entries{};
};

// A shard's tally file.
inline std::string tally_path(const char* const prefix, const unsigned long long index) {
    const std::string result = std::string(prefix) + "." + std::to_string(index);
    return result;
}

// A shard's tallies written for the collect step. False, with a note,
// when it cannot write them or has no --tally.
[[nodiscard]] inline bool write_shard_tallies(const ShardedRun& run, const Tallies& tallies) {
    if (run.tally == nullptr) {
        std::fprintf(stderr, "a sharded run needs --tally PREFIX: its aggregate checks are made by --collect\n");
        return false;
    }
    const std::string path = tally_path(run.tally, run.shard.index);
    const bool written = tallies.write(path);
    if (!written) std::fprintf(stderr, "cannot write the tallies %s\n", path.c_str());
    return written;
}

// The collect step: every shard's tallies combined. False, with a note,
// when one is missing or unreadable.
[[nodiscard]] inline bool collect_tallies(const ShardedRun& run, Tallies& total) {
    bool read = true;
    for (unsigned long long index = 0; index < run.shard.count; ++index) {
        const std::string path = tally_path(run.tally, index);
        if (!total.merge(path)) {
            std::fprintf(stderr, "cannot read the tallies %s\n", path.c_str());
            read = false;
        }
    }
    return read;
}

// ---- cases dealt in program order --------------------------------------
//
// For a test whose items are calls and loop steps in its own code rather
// than one enumeration: main reads `--shard K/N` once (take_case_shard),
// and each case asks next_case() first. The k-th call of the run answers
// whether case k is this shard's (k modulo N == K). Every shard makes the
// same calls in the same order, since a case that is not its own is
// skipped whole and nothing that decides which calls come next is in a
// case, so the N shards together run every case exactly once. The rule
// for the call sites that keeps this true: next_case() is called only
// where the run's path does not depend on what a case found, and never
// inside another case. case_report() prints how many cases this shard ran
// of how many the run reached; the reports of the N shards sum to the
// whole's count, which is the check that the shards cover the whole.

struct CaseDeal final {
    Shard shard{};
    unsigned long long reached = 0;
    unsigned long long ran = 0;
    // The case this shard is running (its number in the run), and when it
    // began; timed until the next next_case() or case_report().
    bool timing = false;
    unsigned long long running = 0;
    std::chrono::steady_clock::time_point began{};
};

// A case of a second or more says how long it took, so a shard near its
// ctest budget names the case that spends it.
inline constexpr long long slow_case_milliseconds = 1000;

inline void end_case_timing(CaseDeal& deal) {
    if (!deal.timing) return;
    deal.timing = false;
    const std::chrono::steady_clock::duration took = std::chrono::steady_clock::now() - deal.began;
    const long long milliseconds = std::chrono::duration_cast<std::chrono::milliseconds>(took).count();
    if (milliseconds >= slow_case_milliseconds) std::printf("case %llu took %lld ms\n", deal.running, milliseconds);
}

inline CaseDeal& case_deal() {
    static CaseDeal deal{};
    return deal;
}

// Reads `--shard K/N` (absent: every case). False when it is malformed.
inline bool take_case_shard(const int count, char** const arguments) {
    const bool result = shard_from_arguments(count, arguments, case_deal().shard);
    return result;
}

inline bool next_case() {
    CaseDeal& deal = case_deal();
    end_case_timing(deal);
    const bool mine = deal.shard.owns(deal.reached);
    if (mine) {
        deal.ran = deal.ran + 1;
        deal.timing = true;
        deal.running = deal.reached;
        deal.began = std::chrono::steady_clock::now();
    }
    deal.reached = deal.reached + 1;
    return mine;
}

// An unsplit run says so: it runs every case, and a program that deals no
// cases in this section (math_tests' other sections) runs all its checks
// with nothing counted.
inline void case_report(const char* const suite) {
    CaseDeal& deal = case_deal();
    end_case_timing(deal);
    if (deal.shard.count > 1) {
        std::printf("%s: shard %llu/%llu ran %llu of %llu cases\n", suite, deal.shard.index, deal.shard.count, deal.ran,
                    deal.reached);
    } else if (deal.reached > 0) {
        std::printf("%s: not split, ran all %llu cases\n", suite, deal.reached);
    } else {
        std::printf("%s: not split, every check ran\n", suite);
    }
}

} // namespace stxlib_tests
