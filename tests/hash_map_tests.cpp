// Tests of HashIndex and HashTextIndex (include/stxlib/hash_map.hpp)
// against a model, through the public calls only.
//
// For each index, a run of 120,000 random operations over a small key
// space (so keys are erased and inserted again), checked after every call:
// - insert, find and erase agree with the model;
// - a key keeps its slot from its insertion to its erasure;
// - no two keys share a slot, and every slot is below slot_end();
// - slots are dense: slot_end() is the most keys the index held at once;
// - two indexes given the same calls assign the same slots;
// - the text index gives each slot's key back (key_at, slot_in_use).
// Then: clear() and a moved-from index are empty; text keys with a zero
// byte, the empty key, and keys that are prefixes of keys.
//
// The table's own invariants, chosen collisions and refused storage are
// tests/stx_hash/linear_table_test.cpp's.

#include "core/checked.hpp"
#include "stxlib/hash_map.hpp"
#include "stxlib/text.hpp"

#include "test_support.hpp"

#include <map>
#include <string>
#include <vector>

namespace {

using stxlib::HashIndex;
using stxlib::HashInserted;
using stxlib::HashInsertion;
using stxlib::HashSlot;
using stxlib::HashTextIndex;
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

// The model beside an index: each key's slot, and each slot's key.
template <typename Key>
struct Model final {
    std::map<Key, u32> slot_of;
    std::map<u32, Key> key_of;
    usize most = 0;

    void inserted(const Key& key, const u32 slot) {
        CHECK(key_of.find(slot) == key_of.end());
        slot_of.emplace(key, slot);
        key_of.emplace(slot, key);
        if (slot_of.size() > most) most = slot_of.size();
    }
    void erased(const Key& key, const u32 slot) {
        CHECK(slot_of.find(key) != slot_of.end() && slot_of[key] == slot);
        slot_of.erase(key);
        key_of.erase(slot);
    }
};

void integer_run() {
    HashIndex index;
    HashIndex twin;
    Model<u64> model;
    Source source{.state = 11};
    CHECK(index.empty() && index.slot_end() == 0 && !index.find(5).found);
    for (usize step = 0; step < 120000; ++step) {
        // Keys spread over 64 bits, from a space of 6,000.
        const u64 key = (source.next() % 6000) * 0x9e3779b97f4a7c15ULL;
        const u64 choice = source.next() % 10;
        const bool was_present = model.slot_of.find(key) != model.slot_of.end();
        if (choice < 5) {
            const HashInserted result = index.insert(key);
            const HashInserted twin_result = twin.insert(key);
            CHECK(result.outcome != HashInsertion::refused);
            CHECK((result.outcome == HashInsertion::present) == was_present);
            CHECK(result.outcome == twin_result.outcome && result.slot == twin_result.slot);
            if (was_present) {
                CHECK(result.slot == model.slot_of[key]);
            } else {
                model.inserted(key, result.slot);
            }
        } else if (choice < 8) {
            const HashSlot result = index.erase(key);
            const HashSlot twin_result = twin.erase(key);
            CHECK(result.found == was_present);
            CHECK(result.found == twin_result.found && result.slot == twin_result.slot);
            if (result.found) model.erased(key, result.slot);
        } else {
            const HashSlot result = index.find(key);
            CHECK(result.found == was_present);
            if (result.found) CHECK(result.slot == model.slot_of[key]);
            CHECK(index.contains(key) == was_present);
        }
        CHECK(index.count() == model.slot_of.size());
        CHECK(static_cast<usize>(index.slot_end()) == model.most);
    }
    std::map<u64, u32>::const_iterator at = model.slot_of.begin();
    while (at != model.slot_of.end()) {
        const HashSlot found = index.find((*at).first);
        CHECK(found.found && found.slot == (*at).second && found.slot < index.slot_end());
        ++at;
    }
    // A moved-from index is empty, and the target has the keys.
    const usize held = index.count();
    HashIndex moved(static_cast<HashIndex&&>(index));
    CHECK(index.empty() && index.slot_end() == 0);
    CHECK(moved.count() == held);
    moved.clear();
    CHECK(moved.empty() && moved.slot_end() == 0 && !moved.find(0).found);
    const HashInserted again = moved.insert(7);
    CHECK(again.outcome == HashInsertion::inserted && again.slot == 0);
}

std::string text_key(const u64 number) {
    // Short and long keys, with shared prefixes; every fifth holds a zero byte.
    std::string key = "key";
    if (number % 5 == 0) key.push_back('\0');
    key += std::to_string(number % 700);
    if (number % 3 == 0) key += std::string(static_cast<usize>(number % 90), 'x');
    return key;
}

void text_run() {
    HashTextIndex index;
    HashTextIndex twin;
    Model<std::string> model;
    Source source{.state = 23};
    CHECK(index.empty() && !index.find(view_of("a")).found && !index.slot_in_use(0));
    for (usize step = 0; step < 120000; ++step) {
        const std::string key = text_key(source.next() % 4000);
        const stxlib::TextView view = view_of(key);
        const u64 choice = source.next() % 10;
        const bool was_present = model.slot_of.find(key) != model.slot_of.end();
        if (choice < 5) {
            const HashInserted result = index.insert(view);
            const HashInserted twin_result = twin.insert(view);
            CHECK(result.outcome != HashInsertion::refused);
            CHECK((result.outcome == HashInsertion::present) == was_present);
            CHECK(result.outcome == twin_result.outcome && result.slot == twin_result.slot);
            if (was_present) {
                CHECK(result.slot == model.slot_of[key]);
            } else {
                model.inserted(key, result.slot);
            }
        } else if (choice < 8) {
            const HashSlot result = index.erase(view);
            const HashSlot twin_result = twin.erase(view);
            CHECK(result.found == was_present);
            CHECK(result.found == twin_result.found && result.slot == twin_result.slot);
            if (result.found) {
                model.erased(key, result.slot);
                CHECK(!index.slot_in_use(result.slot));
            }
        } else {
            const HashSlot result = index.find(view);
            CHECK(result.found == was_present);
            if (result.found) CHECK(result.slot == model.slot_of[key]);
        }
        CHECK(index.count() == model.slot_of.size());
        CHECK(static_cast<usize>(index.slot_end()) == model.most);
    }
    // Every slot gives its key back, and no other slot is in use.
    for (u32 slot = 0; slot < index.slot_end(); ++slot) {
        const std::map<u32, std::string>::const_iterator expected = model.key_of.find(slot);
        CHECK(index.slot_in_use(slot) == (expected != model.key_of.end()));
        if (expected != model.key_of.end()) {
            const stxlib::TextView stored = index.key_at(slot);
            CHECK(std::string(stored.data(), stored.count()) == (*expected).second);
        } else {
            CHECK(index.key_at(slot).count() == 0);
        }
    }
    index.clear();
    CHECK(index.empty() && index.slot_end() == 0);
}

void text_edges() {
    HashTextIndex index;
    const std::string empty;
    const std::string zero(1, '\0');
    const std::string zeros(2, '\0');
    const std::string a = "a";
    const std::string a_zero = std::string("a") + std::string(1, '\0');
    const std::string ab = "ab";
    const std::string* const keys[6] = {&empty, &zero, &zeros, &a, &a_zero, &ab};
    for (u32 which = 0; which < 6; ++which) {
        const HashInserted result = index.insert(view_of(*keys[which]));
        CHECK(result.outcome == HashInsertion::inserted && result.slot == which);
    }
    for (u32 which = 0; which < 6; ++which) {
        const HashSlot found = index.find(view_of(*keys[which]));
        CHECK(found.found && found.slot == which);
        const stxlib::TextView stored = index.key_at(which);
        CHECK(std::string(stored.data() == nullptr ? "" : stored.data(), stored.count()) == *keys[which]);
        CHECK(index.insert(view_of(*keys[which])).outcome == HashInsertion::present);
    }
    // The empty key and the one-zero key are different keys.
    const HashSlot erased = index.erase(view_of(empty));
    CHECK(erased.found && erased.slot == 0);
    CHECK(!index.find(view_of(empty)).found && index.find(view_of(zero)).found);
    // The erased slot goes to the next new key.
    const HashInserted reused = index.insert(view_of(std::string("new")));
    CHECK(reused.outcome == HashInsertion::inserted && reused.slot == 0);
    CHECK(index.count() == 6 && index.slot_end() == 6);
}

} // namespace

int main() {
    integer_run();
    text_run();
    text_edges();
    return stxlib_tests::finish("hash_map");
}
