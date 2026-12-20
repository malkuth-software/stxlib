#pragma once

// BatchQueue<Node>: a lock-free multi-producer, single-consumer batch queue
// (owner, 2026-12-05: "a Concurrent atomic lock-free MPSC batch queue. An
// atomic detach-all Treiber stack"). Producers push nodes onto an atomic
// head with a compare-exchange (a Treiber stack); the one consumer takes
// the whole list at once with one atomic exchange of the head to null, and
// reverses it, so a batch reads in push order.
//
// Nodes: intrusive and the caller's. Node has a member `Node* batch_next`,
// null while the node is not queued (its default), that the queue alone
// writes from the push that takes the node until the Batch hands it back
// (Batch::next writes null again). A queued node's link is never null: the
// oldest queued node links to the queue's bottom marker, not to null, so
// null means "not queued" and nothing else, and a push of a node whose link
// is not null refuses it (BatchPush::queued_already) instead of linking it
// twice (a self-loop, or a lost tail). The push claims the link with one
// compare-exchange from null, so two pushes of one node cannot both place
// it. The link's accesses are atomic (relaxed), so a misuse is refused
// without a data race. The queue allocates
// nothing: nodes come from a pool the caller owns (a fixed array, a free
// list, or the house allocator under the caller's bound), so the queue
// cannot grow without bound by itself. A node belongs to the queue from the
// push that takes it to the take() that hands it back; the producer must
// not touch it in between, and may push it again only once the consumer has
// given it back (through the caller's pool).
//
// The protocol and its memory orders (proofs/genmc/stxlib_batch_queue.c,
// checked under RC11 and IMM; obligation stxlib.batch_queue.
// handoff_weak_memory, include/stxlib/batch_queue.ic.toml):
//   push:  claim the node's link (compare-exchange from null, relaxed;
//          refused when it is not null); load the head (relaxed); write
//          node.batch_next = head, or the bottom marker for an empty head;
//          compare-exchange the head from that value to the node: release
//          on success, relaxed on failure (a failure reloads the head and
//          retries). The release publishes the node's payload and its link.
//   take:  exchange the head with null, acquire. The exchange reads the
//          last push's value; every push is a read-modify-write of the
//          head, so every earlier push's release heads a release sequence
//          that the later pushes continue ([intro.races]), and the acquire
//          synchronises with every push it detaches: the consumer sees each
//          node's payload and link as its producer wrote them.
//   ABA:   none. The consumer never pops one node; it takes the whole list,
//          and a push never reads through the head it replaces, so a head
//          that left and came back (the node detached, recycled and pushed
//          again) is still a correct top for the next push.
//   Progress: lock-free. A push retries only when another push or a take
//          changed the head since its load, so some operation always
//          completes; take is wait-free (one exchange).
//
//   close: exchange the head with the queue's seal, acquire (the consumer
//          only): the nodes queued are handed over as take() hands them,
//          and every later push finds the seal and refuses, leaving the
//          node the caller's. A push either placed its node before the
//          close (the close hands it over) or finds the seal: the head's
//          modification order holds both, so none is stranded. A take
//          after the close finds the seal (the consumer alone writes it,
//          so no push can be between its load and its exchange) and leaves
//          it.
//
// Node is default-constructible: the queue keeps one as its seal, whose
// address marks the closed queue, and one as its bottom marker, whose
// address ends a queued list; neither is ever queued or read.
//
// Thread: push from any thread; take(), close() and the Batch they return
// from the one consumer thread only; empty() and closed() from any thread,
// as hints (closed() true stays true).

#include "stxlib/types.hpp"

namespace stxlib::detail {

// What a push did (BatchQueue::push).
enum class BatchPush : u8 {
    // Queued on an empty queue: the push a waiting consumer is woken for.
    first,
    // Queued behind others, which a consumer was woken for already.
    behind,
    // The queue is closed: nothing queued, the node stays the caller's.
    closed,
    // The node is queued already (here or in another queue), or held in a
    // taken batch not yet handed back: nothing changed.
    queued_already,
};

// ic: stxlib::detail::BatchQueue: generated from include/stxlib/batch_queue.ic.toml by tools/ic_declarations.py; edit
// ic: the declaration, not these lines. Thread: any, unless a call says otherwise.
template <typename Node>
class BatchQueue final {
public:
    // A taken batch, in push order: the consumer's, single-threaded.
    class Batch final {
    public:
        Batch() noexcept = default;
        Batch(Node* const first, const Node* const end) noexcept : next_(first), end_(end) {}
        // The next node and its ownership, or null at the end. The node's
        // batch_next is the queue's no longer (nulled here), so the caller
        // may push it again or return it to its pool. Until then its link
        // is not null, so a push of it is refused.
        [[nodiscard]] Node* next() noexcept {
            Node* const node = next_;
            if (node == nullptr || node == end_) {
                return nullptr;
            }
            next_ = __atomic_load_n(&(*node).batch_next, __ATOMIC_RELAXED);
            __atomic_store_n(&(*node).batch_next, static_cast<Node*>(nullptr), __ATOMIC_RELAXED);
            return node;
        }
        [[nodiscard]] bool exhausted() const noexcept { return next_ == nullptr || next_ == end_; }

    private:
        Node* next_{};
        const Node* end_{};
    };

    constexpr BatchQueue() noexcept = default;
    BatchQueue(const BatchQueue&) = delete;
    BatchQueue& operator=(const BatchQueue&) = delete;
    BatchQueue(BatchQueue&&) = delete;
    BatchQueue& operator=(BatchQueue&&) = delete;

    // Queues `node` (any thread), or refuses it once the queue is closed,
    // or while the node is queued or held in a taken batch.
    // ic: Returns BatchPush. Transfers the node from caller to queue.
    [[nodiscard]] BatchPush push(Node& node) noexcept {
        // The claim: the link from null to the bottom marker, which no
        // queued list's head can be, in one compare.
        Node* unlinked = nullptr;
        if (!__atomic_compare_exchange_n(&node.batch_next, &unlinked, &bottom_, false, __ATOMIC_RELAXED,
                                         __ATOMIC_RELAXED)) {
            return BatchPush::queued_already;
        }
        Node* expected = __atomic_load_n(&head_, __ATOMIC_RELAXED);
        while (true) {
            if (expected == &seal_) {
                __atomic_store_n(&node.batch_next, static_cast<Node*>(nullptr), __ATOMIC_RELAXED);
                return BatchPush::closed;
            }
            __atomic_store_n(&node.batch_next, expected == nullptr ? &bottom_ : expected, __ATOMIC_RELAXED);
            const bool placed = __atomic_compare_exchange_n(&head_, &expected, &node, true, __ATOMIC_RELEASE,
                                                            __ATOMIC_RELAXED);
            if (placed) break;
        }
        const BatchPush result = expected == nullptr ? BatchPush::first : BatchPush::behind;
        return result;
    }

    // Takes every queued node at once (the consumer thread only), in push
    // order. An empty or closed queue gives an empty batch.
    // ic: Returns Batch. Transfers every queued node from queue to caller.
    [[nodiscard]] Batch take() noexcept {
        // Only this thread seals the queue, so a head that is not the seal
        // now is not the seal at the exchange either.
        if (__atomic_load_n(&head_, __ATOMIC_RELAXED) == &seal_) return Batch();
        Node* const taken = __atomic_exchange_n(&head_, static_cast<Node*>(nullptr), __ATOMIC_ACQUIRE);
        const Batch batch = ordered(taken);
        return batch;
    }

    // Closes the queue (the consumer thread only): takes every queued node,
    // as take() does, and seals the head, so every later push refuses.
    // Closing a closed queue gives an empty batch.
    // ic: Returns Batch. Transfers every queued node from queue to caller.
    [[nodiscard]] Batch close() noexcept {
        Node* const taken = __atomic_exchange_n(&head_, &seal_, __ATOMIC_ACQUIRE);
        if (taken == &seal_) return Batch();
        const Batch batch = ordered(taken);
        return batch;
    }

    // Whether the queue held nothing when looked at: a hint, true or false
    // a moment later. The consumer's own take() is the only exact answer.
    // ic: Returns bool.
    [[nodiscard]] bool empty() const noexcept {
        const Node* const head = __atomic_load_n(&head_, __ATOMIC_RELAXED);
        const bool result = head == nullptr || head == &seal_;
        return result;
    }

    // Whether the queue was closed when looked at (any thread): once true,
    // true for ever. The acquire load sees what the consumer did before
    // close().
    // ic: Returns bool.
    [[nodiscard]] bool closed() const noexcept {
        const Node* const head = __atomic_load_n(&head_, __ATOMIC_ACQUIRE);
        const bool result = head == &seal_;
        return result;
    }

private:
    // The detached stack is newest first: reversed, privately, into push
    // order, still ending at the bottom marker, so every node of the batch
    // keeps a link that is not null until the batch hands it back.
    [[nodiscard]] Batch ordered(Node* taken) noexcept {
        if (taken == nullptr) {
            return Batch();
        }
        Node* result = &bottom_;
        while (taken != &bottom_) {
            Node* const following = __atomic_load_n(&(*taken).batch_next, __ATOMIC_RELAXED);
            __atomic_store_n(&(*taken).batch_next, result, __ATOMIC_RELAXED);
            result = taken;
            taken = following;
        }
        const Batch batch(result, &bottom_);
        return batch;
    }

    Node* head_{};
    // Never queued: its address is the closed head.
    Node seal_{};
    // Never queued: its address ends a queued list (the oldest node's
    // link), so a queued node's link is never null.
    Node bottom_{};
};

} // namespace stxlib::detail
