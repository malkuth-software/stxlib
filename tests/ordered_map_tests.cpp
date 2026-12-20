// Tests of OrderedIndex, OrderedTextIndex and the typed ordered maps
// (include/stxlib/ordered_map.hpp) against std::map, through the public
// calls only.
//
// For each index, 60,000 random operations over a small key space, checked
// after every call: insert, find and erase agree with the model; a key
// keeps its slot; slots are dense. After every 500th call: first, last,
// and for a set of probes at_or_after, after and before agree with the
// model, and a walk by after() from first() visits the model's keys in
// order. Text keys include the empty key, keys with zero bytes, and keys
// that are prefixes of keys; their order is the bytes' order.
// The typed maps: values constructed once, destroyed once, never moved;
// an ordered walk reads them in key order.
//
// The tree underneath is enumerated at the boundaries of its fill rule by
// tests/stx_btree/unsync_map_exhaustive_test.cpp.

#include "core/checked.hpp"
#include "stxlib/ordered_map.hpp"
#include "stxlib/text.hpp"

#include "test_support.hpp"

#include <map>
#include <string>
#include <vector>

namespace {

using stxlib::HashInserted;
using stxlib::HashInsertion;
using stxlib::HashSlot;
using stxlib::OrderedIndex;
using stxlib::OrderedTextIndex;
using stxlib::u32;
using stxlib::u64;
using stxlib::usize;

// SplitMix64 (Steele, Lea, Flood).
struct Source final {
    u64 state;
    [[nodiscard]] STXLIB_MODULAR u64 next() noexcept {
        state += 0x9e3779b97f4a7c15ULL;
        u64 z = state;
        z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
        z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
        return z ^ (z >> 31);
    }
};

stxlib::TextView view_of(const std::string& text) {
    const stxlib::OperationResult<stxlib::TextView> validated = stxlib::validate_utf8(text.data(), text.size());
    if (validated.failed()) return stxlib::TextView();
    const stxlib::TextView result = *validated.value();
    return result;
}

// ---- numbers -------------------------------------------------------------------

void check_integer_walks(const OrderedIndex& index, const std::map<u64, u32>& model, const std::vector<u64>& probes) {
    const HashSlot first = index.first();
    const HashSlot last = index.last();
    CHECK(first.found == !model.empty() && last.found == !model.empty());
    if (!model.empty()) {
        CHECK(first.slot == (*model.begin()).second);
        CHECK(last.slot == (*model.rbegin()).second);
    }
    for (usize which = 0; which < probes.size(); ++which) {
        const u64 probe = probes[which];
        const std::map<u64, u32>::const_iterator lower = model.lower_bound(probe);
        const std::map<u64, u32>::const_iterator upper = model.upper_bound(probe);
        const HashSlot at_or_after = index.at_or_after(probe);
        CHECK(at_or_after.found == (lower != model.end()));
        if (at_or_after.found) CHECK(at_or_after.slot == (*lower).second);
        const HashSlot after = index.after(probe);
        CHECK(after.found == (upper != model.end()));
        if (after.found) CHECK(after.slot == (*upper).second);
        const HashSlot before = index.before(probe);
        CHECK(before.found == (lower != model.begin()));
        if (before.found) {
            std::map<u64, u32>::const_iterator previous = lower;
            --previous;
            CHECK(before.slot == (*previous).second);
        }
    }
    // The whole walk, forward.
    std::map<u64, u32>::const_iterator expected = model.begin();
    HashSlot at = index.first();
    while (at.found && expected != model.end()) {
        CHECK(index.key_at(at.slot) == (*expected).first && at.slot == (*expected).second);
        at = index.after(index.key_at(at.slot));
        ++expected;
    }
    CHECK(!at.found && expected == model.end());
}

void integer_run() {
    OrderedIndex index;
    std::map<u64, u32> model;
    usize most = 0;
    Source source{.state = 41};
    std::vector<u64> probes = {0, 1, 2, ~u64{0}, ~u64{0} - 1};
    for (u64 number = 0; number < 40; ++number) probes.push_back(number * 150 * 0x100000001ULL + 7);
    CHECK(index.empty() && !index.first().found && !index.last().found && !index.before(5).found);
    for (usize step = 0; step < 60000; ++step) {
        // 6,000 keys spread over 64 bits, 0 and the greatest among them.
        const u64 draw = source.next() % 6000;
        u64 key = draw * 0x100000001ULL;
        if (draw == 0) key = 0;
        if (draw == 1) key = ~u64{0};
        const u64 choice = source.next() % 10;
        const bool was_present = model.find(key) != model.end();
        if (choice < 5) {
            const HashInserted result = index.insert(key);
            CHECK(result.outcome != HashInsertion::refused);
            CHECK((result.outcome == HashInsertion::present) == was_present);
            if (was_present) {
                CHECK(result.slot == model[key]);
            } else {
                model.emplace(key, result.slot);
                if (model.size() > most) most = model.size();
            }
        } else if (choice < 8) {
            const HashSlot result = index.erase(key);
            CHECK(result.found == was_present);
            if (result.found) {
                CHECK(result.slot == model[key]);
                model.erase(key);
            }
        } else {
            const HashSlot result = index.find(key);
            CHECK(result.found == was_present);
            if (result.found) CHECK(result.slot == model[key] && index.key_at(result.slot) == key);
        }
        CHECK(index.count() == model.size());
        CHECK(static_cast<usize>(index.slot_end()) == most);
        if (step % 500 == 0) check_integer_walks(index, model, probes);
    }
    check_integer_walks(index, model, probes);
    OrderedIndex moved(static_cast<OrderedIndex&&>(index));
    CHECK(index.empty() && moved.count() == model.size());
    moved.clear();
    CHECK(moved.empty() && moved.slot_end() == 0 && !moved.first().found);
}

// ---- text ----------------------------------------------------------------------

std::string text_key(const u64 number) {
    if (number == 0) return std::string();
    if (number == 1) return std::string(1, '\0');
    if (number == 2) return std::string(2, '\0');
    std::string key = "k";
    if (number % 5 == 0) key.push_back('\0');
    key += std::to_string(number % 600);
    if (number % 3 == 0) key += std::string(static_cast<usize>(number % 80), 'x');
    return key;
}

void check_text_walks(const OrderedTextIndex& index, const std::map<std::string, u32>& model,
                      const std::vector<std::string>& probes) {
    const HashSlot first = index.first();
    const HashSlot last = index.last();
    CHECK(first.found == !model.empty() && last.found == !model.empty());
    if (!model.empty()) {
        CHECK(first.slot == (*model.begin()).second);
        CHECK(last.slot == (*model.rbegin()).second);
    }
    for (usize which = 0; which < probes.size(); ++which) {
        const std::string& probe = probes[which];
        const stxlib::TextView view = view_of(probe);
        const std::map<std::string, u32>::const_iterator lower = model.lower_bound(probe);
        const std::map<std::string, u32>::const_iterator upper = model.upper_bound(probe);
        const HashSlot at_or_after = index.at_or_after(view);
        CHECK(at_or_after.found == (lower != model.end()));
        if (at_or_after.found) CHECK(at_or_after.slot == (*lower).second);
        const HashSlot after = index.after(view);
        CHECK(after.found == (upper != model.end()));
        if (after.found) CHECK(after.slot == (*upper).second);
        const HashSlot before = index.before(view);
        CHECK(before.found == (lower != model.begin()));
        if (before.found) {
            std::map<std::string, u32>::const_iterator previous = lower;
            --previous;
            CHECK(before.slot == (*previous).second);
        }
    }
    std::map<std::string, u32>::const_iterator expected = model.begin();
    HashSlot at = index.first();
    while (at.found && expected != model.end()) {
        const stxlib::TextView key = index.key_at(at.slot);
        CHECK(std::string(key.count() == 0 ? "" : key.data(), key.count()) == (*expected).first);
        CHECK(at.slot == (*expected).second);
        at = index.after(key);
        ++expected;
    }
    CHECK(!at.found && expected == model.end());
}

void text_run() {
    OrderedTextIndex index;
    std::map<std::string, u32> model;
    usize most = 0;
    Source source{.state = 43};
    std::vector<std::string> probes;
    for (u64 number = 0; number < 60; ++number) {
        probes.push_back(text_key(number * 67));
        probes.push_back(text_key(number * 67) + "y");
    }
    probes.push_back(std::string("zzz"));
    for (usize step = 0; step < 60000; ++step) {
        const std::string key = text_key(source.next() % 4000);
        const stxlib::TextView view = view_of(key);
        const u64 choice = source.next() % 10;
        const bool was_present = model.find(key) != model.end();
        if (choice < 5) {
            const HashInserted result = index.insert(view);
            CHECK(result.outcome != HashInsertion::refused);
            CHECK((result.outcome == HashInsertion::present) == was_present);
            if (was_present) {
                CHECK(result.slot == model[key]);
            } else {
                model.emplace(key, result.slot);
                if (model.size() > most) most = model.size();
            }
        } else if (choice < 8) {
            const HashSlot result = index.erase(view);
            CHECK(result.found == was_present);
            if (result.found) {
                CHECK(result.slot == model[key]);
                model.erase(key);
                CHECK(!index.slot_in_use(result.slot));
            }
        } else {
            const HashSlot result = index.find(view);
            CHECK(result.found == was_present);
            if (result.found) CHECK(result.slot == model[key]);
        }
        CHECK(index.count() == model.size());
        CHECK(static_cast<usize>(index.slot_end()) == most);
        if (step % 500 == 0) check_text_walks(index, model, probes);
    }
    check_text_walks(index, model, probes);
    index.clear();
    CHECK(index.empty() && index.slot_end() == 0);
}

// ---- the typed maps ------------------------------------------------------------

// A value that stays where it was made.
struct Counted final {
    static inline usize made = 0;
    static inline usize ended = 0;

    explicit Counted(const u64 number) noexcept : value(number) { made += 1; }
    Counted(const Counted&) = delete;
    Counted& operator=(const Counted&) = delete;
    ~Counted() { ended += 1; }

    u64 value;
};

void typed_maps() {
    {
        stxlib::OrderedMap<Counted> map;
        std::map<u64, const Counted*> where;
        for (u64 number = 0; number < 4000; ++number) {
            const u64 key = (number * 7919) % 10007;
            const stxlib::HashPut<Counted> put = map.insert(key, key + 1);
            CHECK(put.inserted && (*put.value).value == key + 1);
            where.emplace(key, put.value);
        }
        for (u64 number = 0; number < 4000; number += 3) {
            const u64 key = (number * 7919) % 10007;
            CHECK(map.erase(key));
            where.erase(key);
        }
        CHECK(map.count() == where.size());
        CHECK(Counted::made - Counted::ended == map.count());
        // An ordered walk reads the values in key order, where they were made.
        std::map<u64, const Counted*>::const_iterator expected = where.begin();
        HashSlot at = map.first();
        while (at.found && expected != where.end()) {
            const stxlib::Optional<stxlib::LiveSlot> live = map.live(at);
            CHECK(map.key_at(at.slot) == (*expected).first && &map.value_at(*live.value()) == (*expected).second);
            CHECK(map.find((*expected).first) == (*expected).second);
            at = map.after(map.key_at(at.slot));
            ++expected;
        }
        CHECK(!at.found && expected == where.end());
    }
    CHECK(Counted::made == Counted::ended);
    {
        stxlib::OrderedTextMap<Counted> map;
        std::map<std::string, const Counted*> where;
        for (u64 number = 0; number < 1500; ++number) {
            const std::string key = text_key(number * 11);
            const stxlib::HashPut<Counted> put = map.insert(view_of(key), number);
            CHECK(put.value != nullptr);
            if (put.inserted) where.emplace(key, put.value);
        }
        std::map<std::string, const Counted*>::const_iterator expected = where.begin();
        HashSlot at = map.first();
        while (at.found && expected != where.end()) {
            const stxlib::TextView key = map.key_at(at.slot);
            CHECK(std::string(key.count() == 0 ? "" : key.data(), key.count()) == (*expected).first);
            const stxlib::Optional<stxlib::LiveSlot> live = map.live(at);
            CHECK(&map.value_at(*live.value()) == (*expected).second);
            at = map.after(key);
            ++expected;
        }
        CHECK(!at.found && expected == where.end());
        map.clear();
        CHECK(map.empty());
    }
    CHECK(Counted::made == Counted::ended);
}

} // namespace

int main() {
    integer_run();
    text_run();
    typed_maps();
    return stxlib_tests::finish("ordered_map");
}
