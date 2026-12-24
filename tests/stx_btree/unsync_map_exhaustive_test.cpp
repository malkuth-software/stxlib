// Enumeration tests of stx_btree::unsync::BBTreeMap at the boundaries of its
// fill rule (audit of 2026-12-01, proofs/stx_btree_graph.md, finding F3).
// The differential test beside this one (unsync_map_test.cpp) runs random
// operations at fixed seeds; this one reaches each boundary on purpose and
// then tries every single operation there.
//
// After every operation of every run:
// - TreeInvariants holds (fills, depths, heads, order, windows at exact
//   prefixes, padding, tags, the shared prefix): lemma B2 and the carried
//   state;
// - two books agree: the pages the allocator has out equal the nodes the
//   invariant walk finds (lemma B3: a split's reserve is exact, nothing
//   leaks, nothing is released twice);
// - the map's entries, forward and backward, equal a std::map's.
//
// The runs (each an item; --shard K/N runs the items K owns):
// - split places: SplitPlace::of over every capacity 12 .. 1023 and every
//   insertion index (lemma B1), by arithmetic;
// - drain families: u64 keys in leaves of 12 (the smallest a layout allows),
//   built in three orders and drained in three; from every state on the way
//   down, every single insertion (one per gap) and every single removal
//   (each family six items, by state, drain_parts);
// - leaf take-one: a minimum leaf beside a full one, on each side;
// - internal boundaries: three-level trees driven to an internal merge, and
//   to an internal node taking one separator from each side, with every
//   single operation near the boundary tried from the states around it
//   (the merge three items, by boundary state, merge_parts);
// - text keys over {0, 'a', 'b'} of length 0 .. 4 (121 keys, embedded zero
//   bytes, keys that are prefixes of keys), bare and behind a short and a
//   long shared prefix, in six orders, with every single removal from the
//   full map and every single insertion into the map lacking one key; and
//   runs of zero bytes, whose zero-padded encodings are all equal.
//
// A run fails if it does not reach the structural events it names: an
// enumeration that never splits or merges proves nothing about them.
//
// Not covered here: internal nodes smaller than their production capacity
// (the layout fixes it, 49 for these keys), and the lanes of find_many and
// insert_many (detail/batch.hpp, a later pass).

#include "algorithms/stx_btree/unsync_map.hpp"
#include "btree_test_support.hpp"
#include "tree_invariants.hpp"

#include "../shard.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace stx_btree = stxlib::stx_btree;

namespace {

using stx_btree_tests::TestFailure;

// 144 bytes: with a u64 key an entry is 152 bytes, 13 of which fill a
// 2 KiB leaf, so a leaf holds 12 keys (checked below).
using Payload = std::array<std::uint8_t, 144>;

[[nodiscard]] Payload payload_of(const std::uint64_t key) noexcept {
    Payload payload{};
    std::size_t index = 0;
    for (index = 0; index < payload.size(); index += 1) {
        payload[index] = static_cast<std::uint8_t>(key >> (8 * (index % 8)));
    }
    return payload;
}

[[nodiscard]] STXLIB_MODULAR Payload payload_of(const std::string& key) noexcept {
    std::uint64_t mixed = 1469598103934665603ULL;
    std::size_t index = 0;
    for (index = 0; index < key.size(); index += 1) {
        const std::uint8_t byte = static_cast<std::uint8_t>(key[index]);
        mixed = (mixed ^ static_cast<std::uint64_t>(byte)) * 1099511628211ULL;
    }
    return payload_of(mixed + key.size());
}

// The second book of lemma B3: pages out, counted where they are given and
// taken back.
struct PageCount final {
    std::size_t live = 0;
};

class CountingPageAllocator final {
public:
    explicit CountingPageAllocator(PageCount* count_source) noexcept : count(count_source) {}

    [[nodiscard]] void* allocate_page(const stx_btree::PageKind kind, const std::size_t bytes,
                                      const std::size_t alignment) const noexcept {
        const stx_btree::MemoryPageAllocator memory_pages{};
        void* const page = memory_pages.allocate_page(kind, bytes, alignment);
        TestFailure::expect(page != nullptr, "pages", "the test machine ran out of memory");
        (*count).live += 1;
        return page;
    }
    void deallocate_page(const stx_btree::PageKind kind, void* const page, const std::size_t bytes,
                         const std::size_t alignment) const noexcept {
        const stx_btree::MemoryPageAllocator memory_pages{};
        memory_pages.deallocate_page(kind, page, bytes, alignment);
        TestFailure::expect((*count).live > 0, "pages", "a page given back was out");
        (*count).live -= 1;
    }
    [[nodiscard]] bool operator==(const CountingPageAllocator& other) const noexcept {
        return count == other.count;
    }

private:
    PageCount* count;
};

template <typename Key>
struct Operation final {
    bool insert = true;
    Key key{};
};

// One map beside its model, with the checks made after every operation.
template <typename Key>
class Session final {
public:
    using Map = stx_btree::unsync::BBTreeMap<Key, Payload, CountingPageAllocator>;
    using Shape = typename Map::Shape;
    using Traits = stx_btree::InlineKeyTraits<Key>;
    using Query = typename Traits::Query;
    using Model = std::map<Key, Payload>;
    using Report = typename stx_btree_tests::TreeInvariants<Shape>::Report;

    explicit Session(const char* const label_text) : label(label_text), map(CountingPageAllocator(&pages)) {}
    Session(const Session&) = delete;
    Session& operator=(const Session&) = delete;

    void insert(const Key& key) {
        const bool inserted = map.try_insert(key, payload_of(key));
        TestFailure::expect(!map.out_of_memory(), label, "memory sufficed");
        const std::pair<typename Model::iterator, bool> expected = model.emplace(key, payload_of(key));
        TestFailure::expect(inserted == expected.second, label, "try_insert agrees with the model");
    }

    void remove(const Key& key) {
        const Query query = Traits::query_of(key);
        const std::optional<typename Map::Entry> removed = map.remove(query);
        const typename Model::iterator found = model.find(key);
        TestFailure::expect(removed.has_value() == (found != model.end()), label, "remove agrees with the model");
        if (removed.has_value()) {
            TestFailure::expect((*removed).key == key, label, "the removed key");
            TestFailure::expect((*removed).value == (*found).second, label, "the removed value");
            model.erase(found);
        }
    }

    void apply(const Operation<Key>& operation) {
        if (operation.insert) {
            insert(operation.key);
        } else {
            remove(operation.key);
        }
    }

    void replay(const std::vector<Operation<Key>>& log) {
        std::size_t index = 0;
        for (index = 0; index < log.size(); index += 1) {
            apply(log[index]);
        }
    }

    // Invariants, the two books of pages, and the entries in both directions.
    Report verify() {
        stx_btree_tests::TreeInvariants<Shape> invariants;
        const Report report = invariants.check(map.tree_for_inspection().root(), model.size());
        TestFailure::expect(report.inexact_prefixes == 0, label, "prefixes are exact");
        TestFailure::expect(map.size() == model.size(), label, "sizes agree");
        TestFailure::expect(pages.live == report.leaves + report.internals, label,
                            "pages out equal the nodes in the tree");
        typename Map::Iterator forward = map.begin();
        typename Model::const_iterator expected = model.begin();
        while (expected != model.end()) {
            TestFailure::expect(forward != map.end(), label, "iteration reaches every entry");
            const typename Map::EntryView entry = *forward;
            TestFailure::expect(entry.key == (*expected).first, label, "iteration keys in order");
            TestFailure::expect(entry.value == (*expected).second, label, "iteration values");
            ++forward;
            ++expected;
        }
        TestFailure::expect(forward == map.end(), label, "iteration ends with the model");
        typename Map::Iterator backward = map.end();
        typename Model::const_reverse_iterator reverse = model.rbegin();
        while (reverse != model.rend()) {
            --backward;
            const typename Map::EntryView entry = *backward;
            TestFailure::expect(entry.key == (*reverse).first, label, "backward iteration keys");
            ++reverse;
        }
        return report;
    }

    // find and lower_bound of each probe against the model.
    void verify_lookups(const std::vector<Key>& probes) {
        std::size_t index = 0;
        for (index = 0; index < probes.size(); index += 1) {
            const Key& probe = probes[index];
            const Query query = Traits::query_of(probe);
            const Payload* const found = map.find(query);
            const typename Model::const_iterator expected = model.find(probe);
            TestFailure::expect((found != nullptr) == (expected != model.end()), label, "find agrees with the model");
            if (found != nullptr) {
                TestFailure::expect(*found == (*expected).second, label, "find's value");
            }
            const typename Map::Iterator bound = map.lower_bound(query);
            const typename Model::const_iterator expected_bound = model.lower_bound(probe);
            if (expected_bound == model.end()) {
                TestFailure::expect(bound == map.end(), label, "lower_bound past the last key");
            } else {
                TestFailure::expect(bound != map.end(), label, "lower_bound finds an entry");
                const typename Map::EntryView entry = *bound;
                TestFailure::expect(entry.key == (*expected_bound).first, label, "lower_bound's key");
            }
        }
    }

    const char* label;
    // Declared before the map: the map gives its pages back when it ends.
    PageCount pages;
    Map map;
    Model model;
};

using IntegerSession = Session<std::uint64_t>;
using IntegerShape = IntegerSession::Shape;
using IntegerOperation = Operation<std::uint64_t>;

static_assert(IntegerShape::leaf.capacity == 12, "the enumeration needs the smallest leaves");
static_assert(IntegerShape::leaf_minimum == 4, "a leaf of 12 is underfull below 4");

// ---------------------------------------------------------------------------
// The shape of a u64 tree, read through the node handles, and the events an
// operation caused, told from the shapes before and after it.
// ---------------------------------------------------------------------------

struct Picture final {
    // Levels of internal nodes above the leaves (0: the root is a leaf).
    std::size_t depth = 0;
    std::size_t internals = 0;
    // Per leaf, in order: its head's key (when it has one), then its keys.
    std::vector<std::vector<std::uint64_t>> leaf_entries;
    std::vector<bool> leaf_has_head;
    std::vector<std::size_t> leaf_lengths;
    // The separators of each parent of leaves, in order; empty when the
    // root is a leaf.
    std::vector<std::size_t> parent_lengths;

    [[nodiscard]] std::size_t leaves() const noexcept {
        return leaf_lengths.size();
    }
};

[[nodiscard]] Picture picture_of(const IntegerSession& session) {
    using Leaf = stx_btree::detail::LeafNode<IntegerShape>;
    using Internal = stx_btree::detail::InternalNode<IntegerShape>;
    using NodePointer = stx_btree::detail::NodePointer;
    Picture picture;
    const NodePointer root = session.map.tree_for_inspection().root();
    if (root.is_null()) {
        return picture;
    }
    std::vector<NodePointer> level;
    level.push_back(root);
    while (!level[0].is_leaf()) {
        std::vector<NodePointer> next;
        const bool parents_of_leaves = Internal::at(level[0]).has_leaf_children();
        std::size_t index = 0;
        for (index = 0; index < level.size(); index += 1) {
            const Internal node = Internal::at(level[index]);
            const std::size_t length = node.length();
            if (parents_of_leaves) {
                picture.parent_lengths.push_back(length);
            }
            std::size_t edge = 0;
            for (edge = 0; edge <= length; edge += 1) {
                next.push_back(node.edge(edge));
            }
        }
        picture.internals += level.size();
        picture.depth += 1;
        level = next;
    }
    std::size_t index = 0;
    for (index = 0; index < level.size(); index += 1) {
        const Leaf leaf = Leaf::at(level[index]);
        std::vector<std::uint64_t> entries;
        if (leaf.has_head()) {
            entries.push_back(leaf.head_key());
        }
        std::size_t key = 0;
        for (key = 0; key < leaf.length(); key += 1) {
            entries.push_back(leaf.key(key));
        }
        picture.leaf_entries.push_back(entries);
        picture.leaf_has_head.push_back(leaf.has_head());
        picture.leaf_lengths.push_back(leaf.length());
    }
    return picture;
}

struct Place final {
    bool found = false;
    std::size_t leaf = 0;
    bool is_head = false;
};

[[nodiscard]] Place place_of(const Picture& picture, const std::uint64_t key) {
    Place place;
    std::size_t leaf = 0;
    for (leaf = 0; leaf < picture.leaf_entries.size(); leaf += 1) {
        const std::vector<std::uint64_t>& entries = picture.leaf_entries[leaf];
        std::size_t index = 0;
        for (index = 0; index < entries.size(); index += 1) {
            if (entries[index] == key) {
                place.found = true;
                place.leaf = leaf;
                place.is_head = index == 0 && picture.leaf_has_head[leaf];
                return place;
            }
        }
    }
    return place;
}

// Which parent of leaves holds leaf `leaf`.
[[nodiscard]] std::size_t parent_of_leaf(const Picture& picture, const std::size_t leaf) {
    std::size_t first = 0;
    std::size_t parent = 0;
    for (parent = 0; parent < picture.parent_lengths.size(); parent += 1) {
        const std::size_t children = picture.parent_lengths[parent] + 1;
        if (leaf < first + children) {
            return parent;
        }
        first += children;
    }
    return 0;
}

// The first leaf under parent `parent`.
[[nodiscard]] std::size_t first_leaf_of_parent(const Picture& picture, const std::size_t parent) {
    std::size_t first = 0;
    std::size_t index = 0;
    for (index = 0; index < parent; index += 1) {
        first += picture.parent_lengths[index] + 1;
    }
    return first;
}

struct Events final {
    std::size_t leaf_split = 0;
    std::size_t internal_split = 0;
    std::size_t root_raised = 0;
    std::size_t leaf_merge = 0;
    std::size_t leaf_took_from_left = 0;
    std::size_t leaf_took_from_right = 0;
    std::size_t internal_merge = 0;
    std::size_t internal_took_from_left = 0;
    std::size_t internal_took_from_right = 0;
    std::size_t root_lowered = 0;
};

void note_insertion(const Picture& before, const Picture& after, Events& events) {
    const bool raised = after.depth > before.depth;
    if (raised) {
        events.root_raised += 1;
    }
    if (after.leaves() > before.leaves()) {
        events.leaf_split += 1;
    }
    const std::size_t new_root = raised ? 1 : 0;
    if (after.internals > before.internals + new_root) {
        events.internal_split += 1;
    }
}

void note_removal(const Picture& before, const Picture& after, const std::uint64_t key, Events& events) {
    const Place place = place_of(before, key);
    if (!place.found) {
        return;
    }
    const bool lowered = after.depth < before.depth;
    if (lowered) {
        events.root_lowered += 1;
    }
    const bool leaf_merged = after.leaves() < before.leaves();
    if (leaf_merged) {
        events.leaf_merge += 1;
    } else if (before.depth > 0) {
        // The leaf that lost an entry ends at its old length only when it
        // took one from a sibling, whose length then fell by one.
        const std::size_t leaf = place.leaf;
        if (after.leaf_lengths[leaf] == before.leaf_lengths[leaf]) {
            const bool from_left = leaf > 0 && after.leaf_lengths[leaf - 1] + 1 == before.leaf_lengths[leaf - 1];
            const bool from_right =
                leaf + 1 < before.leaves() && after.leaf_lengths[leaf + 1] + 1 == before.leaf_lengths[leaf + 1];
            if (from_left) {
                events.leaf_took_from_left += 1;
            } else if (from_right) {
                events.leaf_took_from_right += 1;
            }
        }
    }
    const std::size_t old_root = lowered ? 1 : 0;
    if (before.internals > after.internals + old_root) {
        events.internal_merge += 1;
        return;
    }
    // A leaf merge takes a separator from the leaf's parent. When the
    // parent ends at its old length and a neighbour is one shorter, the
    // parent took one.
    if (leaf_merged && !lowered && before.depth == 2 && after.parent_lengths.size() == before.parent_lengths.size()) {
        const std::size_t parent = parent_of_leaf(before, place.leaf);
        if (after.parent_lengths[parent] == before.parent_lengths[parent]) {
            const bool from_left =
                parent > 0 && after.parent_lengths[parent - 1] + 1 == before.parent_lengths[parent - 1];
            const bool from_right = parent + 1 < before.parent_lengths.size() &&
                                    after.parent_lengths[parent + 1] + 1 == before.parent_lengths[parent + 1];
            if (from_left) {
                events.internal_took_from_left += 1;
            } else if (from_right) {
                events.internal_took_from_right += 1;
            }
        }
    }
}

// Applies one operation to `session`, checks it, and notes its events.
void step(IntegerSession& session, const IntegerOperation& operation, Events& events) {
    const Picture before = picture_of(session);
    session.apply(operation);
    session.verify();
    const Picture after = picture_of(session);
    if (operation.insert) {
        note_insertion(before, after, events);
    } else {
        note_removal(before, after, operation.key, events);
    }
}

// From the state `log` builds: each operation alone, on a fresh map.
void try_each(const char* const label, const std::vector<IntegerOperation>& log, const Picture& before,
              const std::vector<IntegerOperation>& operations, Events& events) {
    std::size_t index = 0;
    for (index = 0; index < operations.size(); index += 1) {
        IntegerSession trial(label);
        trial.replay(log);
        trial.apply(operations[index]);
        trial.verify();
        const Picture after = picture_of(trial);
        if (operations[index].insert) {
            note_insertion(before, after, events);
        } else {
            note_removal(before, after, operations[index].key, events);
        }
    }
}

// ---------------------------------------------------------------------------
// Lemma B1.
// ---------------------------------------------------------------------------

void check_split_places() {
    std::size_t capacity = 0;
    for (capacity = stx_btree::detail::minimum_node_capacity; capacity <= stx_btree::detail::maximum_node_capacity;
         capacity += 1) {
        const std::size_t eighth = capacity / 8;
        const std::size_t minimum = eighth > 4 ? eighth : 4;
        std::size_t insertion = 0;
        for (insertion = 0; insertion <= capacity; insertion += 1) {
            const stx_btree::detail::SplitPlace place = stx_btree::detail::SplitPlace::of(capacity, insertion, minimum);
            TestFailure::expect(place.separator_index < capacity, "split places", "the separator is a live key");
            const std::size_t left_before = place.separator_index;
            const std::size_t right_before = capacity - place.separator_index - 1;
            const std::size_t left = left_before + (place.right ? 0 : 1);
            const std::size_t right = right_before + (place.right ? 1 : 0);
            TestFailure::expect(left >= minimum && right >= minimum, "split places", "both halves keep the minimum");
            TestFailure::expect(left <= capacity && right <= capacity, "split places", "both halves fit");
            const std::size_t target_before = place.right ? right_before : left_before;
            TestFailure::expect(place.index <= target_before, "split places", "the new entry lands inside its half");
        }
    }
    std::printf("%-28s ok\n", "split places");
}

// ---------------------------------------------------------------------------
// Drain families.
// ---------------------------------------------------------------------------

enum class BuildOrder : std::uint8_t { ascending, descending, strided };
enum class DrainOrder : std::uint8_t { first, last, middle };

[[nodiscard]] std::uint64_t built_key(const BuildOrder order, const std::size_t count,
                                      const std::size_t step) noexcept {
    std::size_t rank = step;
    if (order == BuildOrder::descending) {
        rank = count - 1 - step;
    } else if (order == BuildOrder::strided) {
        // 89 is prime and does not divide the count used (240).
        rank = (step * 89) % count;
    }
    return 2 * (static_cast<std::uint64_t>(rank) + 1);
}

// The drain family's states fall into drain_parts parts, every
// drain_parts-th state from `part`: each part walks the whole build and
// drain, and tries the single operations only from its own states, so the
// parts together try every operation from every state once. Six parts:
// one family took over 60 s under TSan (stxlib#16, tsan legs).
constexpr std::size_t drain_parts = 6;

void run_drain_family(const char* const label, const BuildOrder build, const DrainOrder drain,
                      const std::size_t part) {
    constexpr std::size_t count = 240;
    Events events;
    std::vector<IntegerOperation> log;
    IntegerSession base(label);
    std::size_t index = 0;
    for (index = 0; index < count; index += 1) {
        const IntegerOperation operation{.insert = true, .key = built_key(build, count, index)};
        step(base, operation, events);
        log.push_back(operation);
    }
    std::vector<std::uint64_t> probes;
    for (index = 0; index <= 2 * count + 2; index += 1) {
        probes.push_back(index);
    }
    std::size_t trials = 0;
    std::size_t state = 0;
    while (true) {
        if (state % drain_parts == part) {
            const Picture before = picture_of(base);
            base.verify_lookups(probes);
            // One insertion per gap (the odd numbers), one removal per key.
            std::vector<IntegerOperation> operations;
            for (index = 0; index <= count; index += 1) {
                operations.push_back(
                    IntegerOperation{.insert = true, .key = 2 * static_cast<std::uint64_t>(index) + 1});
            }
            IntegerSession::Model::const_iterator present = base.model.begin();
            while (present != base.model.end()) {
                operations.push_back(IntegerOperation{.insert = false, .key = (*present).first});
                ++present;
            }
            try_each(label, log, before, operations, events);
            trials += operations.size();
        }
        state += 1;
        if (base.model.empty()) {
            break;
        }
        IntegerSession::Model::const_iterator victim = base.model.begin();
        if (drain == DrainOrder::last) {
            victim = base.model.end();
            --victim;
        } else if (drain == DrainOrder::middle) {
            std::size_t skip = base.model.size() / 2;
            while (skip > 0) {
                ++victim;
                skip -= 1;
            }
        }
        const IntegerOperation removal{.insert = false, .key = (*victim).first};
        step(base, removal, events);
        log.push_back(removal);
    }
    TestFailure::expect(base.pages.live == 1, label, "a drained map keeps only its root page");
    TestFailure::expect(events.leaf_split > 0, label, "the run split a leaf");
    TestFailure::expect(events.root_raised > 0, label, "the run raised the root");
    TestFailure::expect(events.leaf_merge > 0, label, "the run merged leaves");
    TestFailure::expect(events.root_lowered > 0, label, "the run lowered the root");
    std::printf("%-28s ok  part %zu/%zu, %zu single operations; splits %zu, merges %zu, took %zu+%zu, raised %zu, "
                "lowered %zu\n",
                label, part, drain_parts, trials, events.leaf_split, events.leaf_merge, events.leaf_took_from_left,
                events.leaf_took_from_right, events.root_raised, events.root_lowered);
}

// ---------------------------------------------------------------------------
// A minimum leaf beside a full one.
// ---------------------------------------------------------------------------

// Keys 16, 32, ...: fifteen free numbers after each, for filling a leaf.
[[nodiscard]] std::uint64_t spaced_key(const std::size_t rank) noexcept {
    return 16 * (static_cast<std::uint64_t>(rank) + 1);
}

// Every single removal and one insertion beside each key of leaves
// [first, last] of `picture`.
[[nodiscard]] std::vector<IntegerOperation> operations_around(const Picture& picture, const std::size_t first,
                                                              const std::size_t last) {
    std::vector<IntegerOperation> operations;
    std::size_t leaf = 0;
    for (leaf = first; leaf <= last && leaf < picture.leaves(); leaf += 1) {
        const std::vector<std::uint64_t>& entries = picture.leaf_entries[leaf];
        std::size_t index = 0;
        for (index = 0; index < entries.size(); index += 1) {
            operations.push_back(IntegerOperation{.insert = false, .key = entries[index]});
            operations.push_back(IntegerOperation{.insert = true, .key = entries[index] + 15});
        }
    }
    return operations;
}

// Fills leaf `leaf` to its capacity without splitting it.
void fill_leaf(IntegerSession& session, std::vector<IntegerOperation>& log, const std::size_t leaf, Events& events) {
    std::uint64_t offset = 1;
    for (offset = 1; offset < 15; offset += 1) {
        const Picture picture = picture_of(session);
        const std::vector<std::uint64_t> entries = picture.leaf_entries[leaf];
        std::size_t index = picture.leaf_has_head[leaf] ? 1 : 0;
        for (; index < entries.size(); index += 1) {
            if (picture_of(session).leaf_lengths[leaf] >= IntegerShape::leaf.capacity) {
                return;
            }
            // Below the leaf's last key, so the new key stays in this leaf.
            if (index + 1 == entries.size()) {
                continue;
            }
            if (entries[index] % 16 != 0) {
                continue;
            }
            const IntegerOperation operation{.insert = true, .key = entries[index] + offset};
            step(session, operation, events);
            log.push_back(operation);
        }
    }
}

void run_leaf_take_one(const char* const label, const bool take_from_right) {
    Events events;
    std::vector<IntegerOperation> log;
    IntegerSession base(label);
    std::size_t index = 0;
    for (index = 0; index < 40; index += 1) {
        const IntegerOperation operation{.insert = true, .key = spaced_key(index)};
        step(base, operation, events);
        log.push_back(operation);
    }
    const std::size_t full_leaf = take_from_right ? 1 : 0;
    const std::size_t drained_leaf = take_from_right ? 0 : 1;
    fill_leaf(base, log, full_leaf, events);
    TestFailure::expect(picture_of(base).leaf_lengths[full_leaf] == IntegerShape::leaf.capacity, label,
                        "the sibling was filled");
    std::size_t removals = 0;
    for (removals = 0; removals < 8; removals += 1) {
        const Picture before = picture_of(base);
        try_each(label, log, before, operations_around(before, 0, 2), events);
        const std::vector<std::uint64_t>& entries = before.leaf_entries[drained_leaf];
        // The drained leaf's last key (never its head).
        const IntegerOperation removal{.insert = false, .key = entries[entries.size() - 1]};
        step(base, removal, events);
        log.push_back(removal);
    }
    if (take_from_right) {
        TestFailure::expect(events.leaf_took_from_right > 0, label, "a leaf took an entry from its right sibling");
    } else {
        TestFailure::expect(events.leaf_took_from_left > 0, label, "a leaf took an entry from its left sibling");
    }
    std::printf("%-28s ok  took from left %zu, from right %zu\n", label, events.leaf_took_from_left,
                events.leaf_took_from_right);
}

// ---------------------------------------------------------------------------
// Internal boundaries (three levels).
// ---------------------------------------------------------------------------

enum class InternalScenario : std::uint8_t { merge, take_from_right, take_from_left };

// Splits leaves under parent `parent` until it holds at least `target`
// separators (below its capacity, so it does not split).
void fatten_parent(IntegerSession& session, std::vector<IntegerOperation>& log, const std::size_t parent,
                   const std::size_t target, Events& events) {
    std::uint64_t offset = 1;
    for (offset = 1; offset < 15; offset += 1) {
        const Picture start = picture_of(session);
        const std::size_t first = first_leaf_of_parent(start, parent);
        const std::size_t last = first + start.parent_lengths[parent];
        std::vector<std::uint64_t> bases;
        std::size_t leaf = 0;
        for (leaf = first; leaf <= last; leaf += 1) {
            const std::vector<std::uint64_t>& entries = start.leaf_entries[leaf];
            std::size_t entry = 0;
            // Not the last leaf's last key: a key above it could leave the parent.
            for (entry = 0; entry < entries.size(); entry += 1) {
                const bool is_last = leaf == last && entry + 1 == entries.size();
                if (entries[entry] % 16 == 0 && !is_last) {
                    bases.push_back(entries[entry]);
                }
            }
        }
        std::size_t index = 0;
        for (index = 0; index < bases.size(); index += 1) {
            if (picture_of(session).parent_lengths[parent] >= target) {
                return;
            }
            const IntegerOperation operation{.insert = true, .key = bases[index] + offset};
            step(session, operation, events);
            log.push_back(operation);
        }
    }
}

// The merge in merge_parts parts, as the drain families are: each part
// walks the whole build and drain and tries the single operations only from
// its own boundary states (every merge_parts-th from `part`), so the parts
// together try every operation from every boundary state once. Whole, the
// merge took 57 to over 60 s on the web tree (NUC, 2026-12-23). So that
// every part walks the same states, the merge's drain ends on its own
// events (the root lowered by a drain step, or fewer than three levels),
// not on what a trial did; the takes still end on either, whole.
constexpr std::size_t merge_parts = 3;

void run_internal_boundary(const char* const label, const InternalScenario scenario, const std::size_t part = 0,
                           const std::size_t parts = 1) {
    using Internal = stx_btree::detail::InternalNode<IntegerShape>;
    // From the node's capacity, which follows the pointer width (49 on 64-bit
    // targets, 83 on wasm32): 900 keys and a sibling of 46 on 64-bit targets.
    constexpr std::size_t count = 18 * (Internal::capacity + 1);
    constexpr std::size_t fat = Internal::capacity - 3;
    static_assert(fat < Internal::capacity && fat + 1 + Internal::minimum - 1 > Internal::capacity,
                  "a minimum node cannot merge with the fattened one");
    Events events;
    // The drain steps' own events: the merge's drain ends on these alone.
    Events walked;
    std::vector<IntegerOperation> log;
    IntegerSession base(label);
    std::size_t index = 0;
    for (index = 0; index < count; index += 1) {
        const IntegerOperation operation{.insert = true, .key = spaced_key(index)};
        step(base, operation, events);
        log.push_back(operation);
    }
    TestFailure::expect(events.internal_split > 0, label, "the build split an internal node");
    TestFailure::expect(picture_of(base).depth == 2, label, "the build made three levels");
    TestFailure::expect(picture_of(base).parent_lengths.size() >= 3, label, "the build made three parents of leaves");
    // The parent that is drained, and the one beside it that is fattened.
    const std::size_t drained = scenario == InternalScenario::take_from_left ? 1 : 0;
    if (scenario != InternalScenario::merge) {
        const std::size_t fattened = scenario == InternalScenario::take_from_left ? 0 : 1;
        fatten_parent(base, log, fattened, fat, events);
        TestFailure::expect(picture_of(base).parent_lengths[fattened] >= fat, label, "the sibling was fattened");
    }
    std::size_t trials = 0;
    std::size_t steps = 0;
    std::size_t boundary_state = 0;
    std::size_t states_tried = 0;
    while (true) {
        const Picture before = picture_of(base);
        bool reached = events.internal_took_from_left > 0;
        if (scenario == InternalScenario::merge) {
            reached = walked.root_lowered > 0;
        } else if (scenario == InternalScenario::take_from_right) {
            reached = events.internal_took_from_right > 0;
        }
        if (reached || before.depth < 2 || before.parent_lengths.size() <= drained) {
            break;
        }
        const std::size_t first = first_leaf_of_parent(before, drained);
        const std::size_t children = before.parent_lengths[drained] + 1;
        // At the boundary: every single operation under the drained parent
        // and in the two nearest leaves of each neighbour.
        if (before.parent_lengths[drained] <= Internal::minimum) {
            if (boundary_state % parts == part) {
                const std::size_t from = first >= 2 ? first - 2 : 0;
                const std::vector<IntegerOperation> operations = operations_around(before, from, first + children + 1);
                try_each(label, log, before, operations, events);
                trials += operations.size();
                states_tried += 1;
            }
            boundary_state += 1;
        }
        // Drains the parent's first leaf: its first key that is not a head.
        const std::vector<std::uint64_t>& entries = before.leaf_entries[first];
        const std::size_t victim = before.leaf_has_head[first] ? 1 : 0;
        const IntegerOperation removal{.insert = false, .key = entries[victim]};
        step(base, removal, events);
        note_removal(before, picture_of(base), removal.key, walked);
        log.push_back(removal);
        steps += 1;
        TestFailure::expect(steps < 16 * count, label, "the drain ended");
    }
    if (scenario == InternalScenario::merge) {
        TestFailure::expect(events.internal_merge > 0, label, "internal nodes merged");
        TestFailure::expect(events.root_lowered > 0, label, "the root was lowered from three levels");
    } else if (scenario == InternalScenario::take_from_right) {
        TestFailure::expect(events.internal_took_from_right > 0, label, "an internal node took from its right sibling");
    } else {
        TestFailure::expect(events.internal_took_from_left > 0, label, "an internal node took from its left sibling");
    }
    // The part's states and operations: summed over the parts, at least
    // the whole run's before the merge was split (its line gave only the
    // operations: 2646 natively, NUC round 12, 2026-12-23).
    std::printf("%-28s ok  part %zu/%zu, %zu single operations at the boundary from %zu of %zu boundary states; "
                "internal merges %zu, took %zu+%zu\n",
                label, part, parts, trials, states_tried, boundary_state, events.internal_merge,
                events.internal_took_from_left, events.internal_took_from_right);
}

// ---------------------------------------------------------------------------
// Text keys.
// ---------------------------------------------------------------------------

using TextSession = Session<std::string>;
using TextOperation = Operation<std::string>;

// Every string over {0, 'a', 'b'} of length 0 .. 4 behind `prefix`, in order.
[[nodiscard]] std::vector<std::string> text_keys(const std::string& prefix) {
    const char symbols[3] = {'\0', 'a', 'b'};
    std::vector<std::string> keys;
    std::size_t length = 0;
    for (length = 0; length <= 4; length += 1) {
        std::size_t combinations = 1;
        std::size_t position = 0;
        for (position = 0; position < length; position += 1) {
            combinations *= 3;
        }
        std::size_t code = 0;
        for (code = 0; code < combinations; code += 1) {
            std::string key = prefix;
            std::size_t rest = code;
            for (position = 0; position < length; position += 1) {
                key.push_back(symbols[rest % 3]);
                rest /= 3;
            }
            keys.push_back(key);
        }
    }
    return keys;
}

// Runs of 0 .. 47 zero bytes behind `prefix`, then two keys above them. Any
// two of the runs have equal zero-padded encodings, so nodes between two of
// them record the longest prefix a node can (65535) and every window there
// is zero: lengths alone order the keys (hash tags in leaves, the length
// comparison in ties).
[[nodiscard]] std::vector<std::string> zero_run_keys(const std::string& prefix) {
    std::vector<std::string> keys;
    std::size_t length = 0;
    for (length = 0; length < 48; length += 1) {
        keys.push_back(prefix + std::string(length, '\0'));
    }
    keys.push_back(prefix + "a");
    keys.push_back(prefix + "b");
    return keys;
}

[[nodiscard]] std::size_t common_divisor(std::size_t a, std::size_t b) noexcept {
    while (b != 0) {
        const std::size_t rest = a % b;
        a = b;
        b = rest;
    }
    return a;
}

// The first stride at or above `wanted` (taken below count) that visits
// every one of `count` keys.
[[nodiscard]] std::size_t full_stride(const std::size_t count, const std::size_t wanted) noexcept {
    std::size_t stride = wanted % count;
    if (stride == 0) {
        stride = 1;
    }
    while (common_divisor(stride, count) != 1) {
        stride += 1;
    }
    return stride;
}

void run_text(const char* const label, const std::vector<std::string>& keys) {
    const std::size_t count = keys.size();
    // Probes: every key, and each key with one more byte of each kind.
    std::vector<std::string> probes = keys;
    std::size_t index = 0;
    for (index = 0; index < count; index += 1) {
        probes.push_back(keys[index] + std::string(1, '\0'));
        probes.push_back(keys[index] + "c");
    }
    probes.push_back(std::string());
    probes.push_back(std::string("zz"));
    // The generation order, its reverse, and four strides that visit every key.
    const std::size_t strides[6] = {1,
                                    count - 1,
                                    full_stride(count, 7),
                                    full_stride(count, 31),
                                    full_stride(count, 50),
                                    full_stride(count, 113)};
    std::size_t order = 0;
    for (order = 0; order < 6; order += 1) {
        TextSession session(label);
        for (index = 0; index < count; index += 1) {
            session.insert(keys[(index * strides[order]) % count]);
            session.verify();
        }
        session.verify_lookups(probes);
        // Drained by the next order.
        const std::size_t drain = strides[(order + 1) % 6];
        for (index = 0; index < count; index += 1) {
            session.remove(keys[(index * drain) % count]);
            session.verify();
            if (index % 16 == 0) {
                session.verify_lookups(probes);
            }
        }
        TestFailure::expect(session.pages.live == 1, label, "a drained map keeps only its root page");
    }
    // Every single removal from the full map, and every single insertion
    // into the map lacking that key, in two build orders.
    const std::size_t build_strides[2] = {1, full_stride(count, 31)};
    for (order = 0; order < 2; order += 1) {
        std::size_t missing = 0;
        for (missing = 0; missing < count; missing += 1) {
            TextSession full(label);
            TextSession lacking(label);
            for (index = 0; index < count; index += 1) {
                const std::size_t rank = (index * build_strides[order]) % count;
                full.insert(keys[rank]);
                if (rank != missing) {
                    lacking.insert(keys[rank]);
                }
            }
            full.remove(keys[missing]);
            full.verify();
            lacking.verify();
            lacking.insert(keys[missing]);
            lacking.verify();
        }
    }
    std::printf("%-28s ok  %zu keys, leaves of %zu\n", label, count, TextSession::Shape::leaf.capacity);
}

} // namespace

int main(const int argument_count, char** const arguments) {
    stxlib_tests::Shard shard;
    if (!stxlib_tests::shard_from_arguments(argument_count, arguments, shard)) {
        std::fprintf(stderr, "usage: stxlib_unsync_map_exhaustive_tests [--shard K/N]\n");
        return 2;
    }
    unsigned long long item = 0;
    if (shard.owns(item)) {
        check_split_places();
        run_leaf_take_one("leaf takes from right", true);
        run_leaf_take_one("leaf takes from left", false);
    }
    item += 1;
    const BuildOrder builds[3] = {BuildOrder::ascending, BuildOrder::descending, BuildOrder::strided};
    const DrainOrder drains[3] = {DrainOrder::first, DrainOrder::last, DrainOrder::middle};
    const char* const drain_labels[9] = {
        "ascending, drain first",  "ascending, drain last",  "ascending, drain middle",
        "descending, drain first", "descending, drain last", "descending, drain middle",
        "strided, drain first",    "strided, drain last",    "strided, drain middle"};
    std::size_t build = 0;
    for (build = 0; build < 3; build += 1) {
        std::size_t drain = 0;
        for (drain = 0; drain < 3; drain += 1) {
            std::size_t part = 0;
            for (part = 0; part < drain_parts; part += 1) {
                if (shard.owns(item)) {
                    run_drain_family(drain_labels[3 * build + drain], builds[build], drains[drain], part);
                }
                item += 1;
            }
        }
    }
    std::size_t merge_part = 0;
    for (merge_part = 0; merge_part < merge_parts; merge_part += 1) {
        if (shard.owns(item)) {
            run_internal_boundary("internal merge", InternalScenario::merge, merge_part, merge_parts);
        }
        item += 1;
    }
    if (shard.owns(item)) {
        run_internal_boundary("internal takes from right", InternalScenario::take_from_right);
    }
    item += 1;
    if (shard.owns(item)) {
        run_internal_boundary("internal takes from left", InternalScenario::take_from_left);
    }
    item += 1;
    if (shard.owns(item)) {
        run_text("text", text_keys(std::string()));
    }
    item += 1;
    if (shard.owns(item)) {
        run_text("text, short prefix", text_keys(std::string("pre")));
    }
    item += 1;
    if (shard.owns(item)) {
        // Longer than the 64 bytes a tree keeps of what every key shares.
        run_text("text, long prefix", text_keys(std::string(70, 'x')));
    }
    item += 1;
    if (shard.owns(item)) {
        run_text("zero runs", zero_run_keys(std::string()));
        run_text("zero runs, long prefix", zero_run_keys(std::string(70, 'x')));
    }
    item += 1;
    std::printf("stx_btree unsync map enumeration, shard %llu/%llu of %llu items: ok\n", shard.index, shard.count,
                item);
    return 0;
}
