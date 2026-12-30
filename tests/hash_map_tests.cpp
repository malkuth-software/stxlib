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
// - the integer index gives each slot's key back too.
// Then: clear() and a moved-from index are empty; text keys with a zero
// byte, the empty key, and keys that are prefixes of keys.
//
// The typed maps (HashMap<Value>, HashTextMap<Value>), with a value type
// that cannot be copied or moved and counts its constructions and
// destructions: every value is constructed once and destroyed once; a
// value's address does not change while its key is in the map, through
// 20,000 further insertions and erasures; iteration by slot visits each
// entry once; clear, move and destruction end every value.
//
// Move assignment from a map that lives inside one of the target's own
// values (`map = move((*map.find(key)).children)`), for all four typed
// maps (HashMap, HashTextMap, OrderedMap, OrderedTextMap): the target ends
// up with the source's entries, each value is ended once, and the map
// works afterwards. Each case first checks that the source is a member
// of a value found through the target, so a case that never aliased
// cannot pass for one that did. Under AddressSanitizer the clear-first order is a use
// after free here; in any build, its values are read after their end.
//
// The table's own invariants, chosen collisions and refused storage are
// tests/stx_hash/linear_table_test.cpp's.

#include "core/checked.hpp"
#include "stxlib/hash_map.hpp"
#include "stxlib/ordered_map.hpp"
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
    for (u32 slot = 0; slot < index.slot_end(); ++slot) {
        const std::map<u32, u64>::const_iterator expected = model.key_of.find(slot);
        CHECK(index.slot_in_use(slot) == (expected != model.key_of.end()));
        if (expected != model.key_of.end()) CHECK(index.key_at(slot) == (*expected).second);
    }
    CHECK(!index.slot_in_use(index.slot_end()));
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
    Counted::made = 0;
    Counted::ended = 0;
    {
        stxlib::HashMap<Counted> map;
        std::map<u64, const Counted*> where;
        Source source{.state = 31};
        CHECK(map.empty() && map.find(1) == nullptr);
        // 3,000 keys that stay, their addresses kept.
        for (u64 key = 0; key < 3000; ++key) {
            const stxlib::HashPut<Counted> put = map.insert(key * 7919, key);
            CHECK(put.inserted && put.value != nullptr && (*put.value).value == key);
            where.emplace(key * 7919, put.value);
        }
        const stxlib::HashPut<Counted> again = map.insert(0, u64{99});
        CHECK(!again.inserted && again.value == where[0] && (*again.value).value == 0);
        // 20,000 insertions and erasures of other keys around them.
        usize others = 0;
        for (usize step = 0; step < 20000; ++step) {
            const u64 key = 1 + (source.next() % 5000) * 7919 + 3;
            if (source.next() % 2 == 0) {
                const stxlib::HashPut<Counted> put = map.insert(key, key);
                CHECK(put.value != nullptr && (*put.value).value == key);
                if (put.inserted) others += 1;
            } else if (map.erase(key)) {
                others -= 1;
            }
        }
        CHECK(map.count() == 3000 + others);
        std::map<u64, const Counted*>::const_iterator at = where.begin();
        while (at != where.end()) {
            const Counted* const found = map.find((*at).first);
            CHECK(found == (*at).second && (*found).value * 7919 == (*at).first);
            ++at;
        }
        // Iteration by slot visits each entry once.
        usize visited = 0;
        for (stxlib::Optional<stxlib::LiveSlot> at = map.first_live(); at.present(); at = map.next_live(*at.value())) {
            const stxlib::LiveSlot slot = *at.value();
            visited += 1;
            CHECK(map.find(map.key_at(slot)) == &map.value_at(slot));
        }
        CHECK(visited == map.count());
        CHECK(Counted::made - Counted::ended == map.count());
        // A moved map keeps the values where they are.
        stxlib::HashMap<Counted> moved(static_cast<stxlib::HashMap<Counted>&&>(map));
        CHECK(map.empty() && moved.count() == 3000 + others);
        CHECK(moved.find(7919) == where[7919]);
        CHECK(moved.erase(7919) && !moved.erase(7919) && moved.find(7919) == nullptr);
        CHECK(Counted::made - Counted::ended == moved.count());
    }
    CHECK(Counted::made == Counted::ended);

    Counted::made = 0;
    Counted::ended = 0;
    {
        stxlib::HashTextMap<Counted> map;
        std::map<std::string, const Counted*> where;
        for (u64 number = 0; number < 2000; ++number) {
            const std::string key = text_key(number * 13);
            const stxlib::HashPut<Counted> put = map.insert(view_of(key), number);
            CHECK(put.value != nullptr);
            if (put.inserted) where.emplace(key, put.value);
        }
        CHECK(map.count() == where.size());
        std::map<std::string, const Counted*>::const_iterator at = where.begin();
        while (at != where.end()) {
            CHECK(map.find(view_of((*at).first)) == (*at).second);
            ++at;
        }
        usize visited = 0;
        for (stxlib::Optional<stxlib::LiveSlot> at = map.first_live(); at.present(); at = map.next_live(*at.value())) {
            const stxlib::LiveSlot slot = *at.value();
            visited += 1;
            const stxlib::TextView key = map.key_at(slot);
            CHECK(where[std::string(key.data(), key.count())] == &map.value_at(slot));
        }
        CHECK(visited == map.count());
        map.clear();
        CHECK(map.empty() && Counted::made == Counted::ended);
        const stxlib::HashPut<Counted> put = map.insert(view_of(std::string("after")), u64{5});
        CHECK(put.inserted && (*put.value).value == 5);
    }
    CHECK(Counted::made == Counted::ended);
}

// A value that holds a map of its own kind, counting its lives.
template <template <typename> class MapOf>
struct Nested final {
    explicit Nested(const u64 tag_value) noexcept : tag(tag_value) { made += 1; }
    Nested(const Nested&) = delete;
    Nested& operator=(const Nested&) = delete;
    ~Nested() { ended += 1; }

    MapOf<Nested> children;
    u64 tag;
    static inline usize made = 0;
    static inline usize ended = 0;
};

struct IntegerKeys final {
    [[nodiscard]] u64 key(const u64 number) const { return number; }
};

struct TextKeys final {
    std::string texts[10]{"k0", "k1", "k2", "k3", "k4", "k5", "k6", "k7", "k8", "k9"};
    [[nodiscard]] stxlib::TextView key(const u64 number) const { return view_of(texts[number]); }
};

template <template <typename> class MapOf, typename Keys>
void nested_source_move() {
    using Node = Nested<MapOf>;
    const Keys keys{};
    Node::made = 0;
    Node::ended = 0;
    {
        MapOf<Node> map;
        CHECK(map.insert(keys.key(1), u64{10}).inserted);
        CHECK(map.insert(keys.key(2), u64{20}).inserted);
        Node* const holder = map.find(keys.key(1));
        CHECK(holder != nullptr);
        CHECK((*(*holder).children.insert(keys.key(7), u64{70}).value).tag == 70);
        CHECK((*(*holder).children.insert(keys.key(8), u64{80}).value).tag == 80);
        MapOf<Node>& source = (*holder).children;
        // The case aliases: the source is a member of a value the target
        // holds, found through the target.
        CHECK(&source == &(*map.find(keys.key(1))).children);
        CHECK(Node::made == 4 && Node::ended == 0);
        map = static_cast<MapOf<Node>&&>(source);
        // The two values the target had are ended, once each; the source's
        // two are the target's now, where they were.
        CHECK(Node::ended == 2);
        CHECK(map.count() == 2);
        CHECK(map.find(keys.key(1)) == nullptr && map.find(keys.key(2)) == nullptr);
        const Node* const seven = map.find(keys.key(7));
        const Node* const eight = map.find(keys.key(8));
        CHECK(seven != nullptr && (*seven).tag == 70);
        CHECK(eight != nullptr && (*eight).tag == 80);
        // The map works afterwards.
        CHECK(map.insert(keys.key(9), u64{90}).inserted);
        CHECK(map.erase(keys.key(7)) && map.count() == 2);
        CHECK(Node::made - Node::ended == 2);
    }
    CHECK(Node::made == Node::ended);
}

void nested_source_moves() {
    nested_source_move<stxlib::HashMap, IntegerKeys>();
    nested_source_move<stxlib::HashTextMap, TextKeys>();
    nested_source_move<stxlib::OrderedMap, IntegerKeys>();
    nested_source_move<stxlib::OrderedTextMap, TextKeys>();
}

} // namespace

int main() {
    integer_run();
    text_run();
    text_edges();
    typed_maps();
    nested_source_moves();
    return stxlib_tests::finish("hash_map");
}
