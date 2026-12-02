#pragma once

// Batched lookups (bbtree tree/batch.rs; D53). A
// lookup is a chain of dependent cache misses; one key's chain does not
// overlap the next one's. Here each key descends in its own lane: a small
// state machine that, before reading a line it may not have, prefetches it
// and yields, so that a round-robin over the lanes overlaps their waits.
//
// bbtree writes lanes as Rust async blocks polled by a private executor;
// the house style excludes coroutines, so each lane is an explicit state
// machine with the same stages:
//
//   before the lane reads    it prefetches, then yields
//   the root's search        the query's window (byte strings)
//   a chosen edge            that edge's line
//   a child internal node    the child's header line
//   its leaf                 the leaf's header line
//   a unique leaf candidate  the candidate's entry
//
// Prefetch hints go through detail/prefetch.hpp only (D46).

#include "algorithms/stx_btree/detail/inlining.hpp"
#include "algorithms/stx_btree/detail/node.hpp"
#include "algorithms/stx_btree/detail/prefetch.hpp"
#include "algorithms/stx_btree/detail/root_page.hpp"
#include "stxlib/types.hpp"

#include <bit>
#include <cstddef>
#include <cstdint>

namespace stxlib::stx_btree::detail {

// Lanes are run in groups of at most this many, one live bit each.
inline constexpr std::size_t lanes_per_round = 64;

enum class LaneState : std::uint8_t { start, route, follow, child, leaf, candidate, done };

// Whether a tree of this many entries is past about an L2 of leaf pages,
// below which lanes cost more than they save (bbtree Tree::batches).
template <typename Shape>
class BatchCutoff final {
public:
    [[nodiscard]] static bool batches(std::size_t length) noexcept {
        const std::size_t page_count = (1024 * 1024) / Shape::leaf.page_bytes;
        const std::size_t pages_in_l2 = page_count > 0 ? page_count : 1;
        const std::size_t entries_per_leaf = Shape::leaf.capacity * 7 / 10 + 1;
        return length >= pages_in_l2 * entries_per_leaf;
    }
};

// The unsync map's batched lookup.
template <typename Shape>
class UnsyncBatch final {
public:
    using Key = typename Shape::KeyType;
    using Value = typename Shape::ValueType;
    using Query = typename Shape::Query;
    using Traits = typename Shape::Traits;
    using Leaf = LeafNode<Shape>;
    using Internal = InternalNode<Shape>;

    struct Lane final {
        const Query* query = nullptr;
        std::byte* node = nullptr;
        std::size_t index = 0;
        LaneState state = LaneState::start;
    };

    // results[i] gets query i's value pointer or null. `root` is the tree's
    // root (non-null), an internal node.
    static void find_many(NodePointer root, const Query* queries, Value** results, std::size_t count) noexcept {
        std::size_t first = 0;
        while (first < count) {
            const std::size_t remaining = count - first;
            const std::size_t group = remaining < lanes_per_round ? remaining : lanes_per_round;
            run_group(root, queries + first, results + first, group);
            first += group;
        }
    }

    // Where an insert goes, found read-only ahead of the batch's changes
    // (bbtree Destination): a leaf with its length when searched and the
    // search's answer, a separator equal to the key, or "from the root" for
    // a key outside the shared prefix or a destination a change made stale.
    enum class DestinationKind : std::uint8_t { from_root, leaf, separator };

    struct Destination final {
        DestinationKind kind = DestinationKind::from_root;
        std::byte* node = nullptr;
        std::size_t searched_length = 0;
        bool found = false;
        std::size_t index = 0;
    };

    static void find_destinations(NodePointer root, const Query* queries, Destination* destinations, std::size_t count) noexcept {
        std::size_t first = 0;
        while (first < count) {
            const std::size_t remaining = count - first;
            const std::size_t group = remaining < lanes_per_round ? remaining : lanes_per_round;
            run_destination_group(root, queries + first, destinations + first, group);
            first += group;
        }
    }

private:
    static void run_destination_group(NodePointer root, const Query* queries, Destination* destinations, std::size_t count) noexcept {
        Lane lanes[lanes_per_round];
        std::uint64_t live = 0;
        std::size_t index = 0;
        for (index = 0; index < count; index += 1) {
            lanes[index] = Lane{.query = queries + index, .node = root.page(), .index = 0, .state = LaneState::start};
            destinations[index] = Destination{};
            live |= static_cast<std::uint64_t>(1) << index;
        }
        while (live != 0) {
            std::uint64_t round = live;
            while (round != 0) {
                const u32 lane_index = static_cast<u32>(std::countr_zero(round));
                round &= round - 1;
                destination_step(root, lanes[lane_index], destinations[lane_index]);
                if (lanes[lane_index].state == LaneState::done) {
                    live &= ~(static_cast<std::uint64_t>(1) << lane_index);
                }
            }
        }
    }

    STXLIB_BTREE_ALWAYS_INLINE static void destination_step(NodePointer root, Lane& lane, Destination& destination) noexcept {
        const Query& query = *lane.query;
        switch (lane.state) {
        case LaneState::start: {
            const RootPage<Shape> root_page = RootPage<Shape>{root.page()};
            const std::size_t length = root_page.shared_length();
            if (length != 0 && Traits::compare_shared(query, root_page.shared_bytes(), length) != 0) {
                lane.state = LaneState::done;
                return;
            }
            lane.state = LaneState::route;
            return;
        }
        case LaneState::route: {
            const Internal node = Internal{lane.node};
            const typename Internal::SearchResult result_at = node.search(query);
            if (result_at.found) {
                destination = Destination{
                    .kind = DestinationKind::separator, .node = node.page, .searched_length = 0,
                    .found = true, .index = result_at.index};
                lane.state = LaneState::done;
                return;
            }
            lane.index = result_at.index;
            Prefetcher::hint(node.edges() + result_at.index);
            lane.state = LaneState::follow;
            return;
        }
        case LaneState::follow: {
            const NodePointer child = Internal{lane.node}.edge(lane.index);
            lane.node = child.page();
            Prefetcher::hint(child.page());
            lane.state = child.is_leaf() ? LaneState::leaf : LaneState::route;
            return;
        }
        case LaneState::leaf: {
            const Leaf leaf = Leaf{lane.node};
            const typename Leaf::SearchResult result_at = leaf.search(query);
            if (!result_at.found && result_at.index < leaf.length()) {
                Prefetcher::hint(leaf.entry(result_at.index + 1));
            }
            destination = Destination{
                .kind = DestinationKind::leaf, .node = leaf.page, .searched_length = leaf.length(),
                .found = result_at.found, .index = result_at.index};
            lane.state = LaneState::done;
            return;
        }
        case LaneState::child:
        case LaneState::candidate:
        case LaneState::done:
            break;
        }
        lane.state = LaneState::done;
    }

    static void run_group(NodePointer root, const Query* queries, Value** results, std::size_t count) noexcept {
        Lane lanes[lanes_per_round];
        std::uint64_t live = 0;
        std::size_t index = 0;
        for (index = 0; index < count; index += 1) {
            lanes[index] = Lane{.query = queries + index, .node = root.page(), .index = 0, .state = LaneState::start};
            results[index] = nullptr;
            live |= static_cast<std::uint64_t>(1) << index;
        }
        while (live != 0) {
            std::uint64_t round = live;
            while (round != 0) {
                const u32 lane_index = static_cast<u32>(std::countr_zero(round));
                round &= round - 1;
                step(root, lanes[lane_index], results[lane_index]);
                if (lanes[lane_index].state == LaneState::done) {
                    live &= ~(static_cast<std::uint64_t>(1) << lane_index);
                }
            }
        }
    }

    // One stage; ends having prefetched what the next stage reads.
    STXLIB_BTREE_ALWAYS_INLINE static void step(NodePointer root, Lane& lane, Value*& result) noexcept {
        const Query& query = *lane.query;
        switch (lane.state) {
        case LaneState::start: {
            const RootPage<Shape> root_page = RootPage<Shape>{root.page()};
            const std::size_t length = root_page.shared_length();
            if (length != 0 && Traits::compare_shared(query, root_page.shared_bytes(), length) != 0) {
                lane.state = LaneState::done;
                return;
            }
            lane.state = LaneState::route;
            return;
        }
        case LaneState::route: {
            const Internal node = Internal{lane.node};
            const typename Internal::SearchResult result_at = node.search(query);
            if (result_at.found) {
                const Leaf head_leaf = node.head_leaf(result_at.index);
                result = &head_leaf.head_value();
                lane.state = LaneState::done;
                return;
            }
            lane.index = result_at.index;
            Prefetcher::hint(node.edges() + result_at.index);
            lane.state = LaneState::follow;
            return;
        }
        case LaneState::follow: {
            const NodePointer child = Internal{lane.node}.edge(lane.index);
            lane.node = child.page();
            Prefetcher::hint(child.page());
            lane.state = child.is_leaf() ? LaneState::leaf : LaneState::route;
            return;
        }
        case LaneState::leaf: {
            const Leaf leaf = Leaf{lane.node};
            const EqualRange range = leaf.candidates(query);
            const std::size_t candidates = range.end - range.begin;
            if (candidates == 0) {
                lane.state = LaneState::done;
                return;
            }
            if (candidates == 1) {
                lane.index = range.begin;
                Prefetcher::hint(leaf.entry(range.begin + 1));
                lane.state = LaneState::candidate;
                return;
            }
            const std::size_t found = leaf.find(query);
            result = found == Leaf::absent ? nullptr : &leaf.value(found);
            lane.state = LaneState::done;
            return;
        }
        case LaneState::candidate: {
            const Leaf leaf = Leaf{lane.node};
            const std::size_t equal_length = leaf.prefix_length() + Leaf::width;
            const bool equal = Traits::equal_from(query, leaf.key(lane.index), equal_length);
            result = equal ? &leaf.value(lane.index) : nullptr;
            lane.state = LaneState::done;
            return;
        }
        case LaneState::child:
        case LaneState::done:
            break;
        }
        lane.state = LaneState::done;
    }
};

// The shared map's batched lookup (LatchedBatch) moved to deprecated_code
// with the shared map, by owner decision Q6 of 2026-12-01.

} // namespace stxlib::stx_btree::detail
