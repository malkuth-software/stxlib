#pragma once

// BatchQueue<Node>: a lock-free multi-producer, single-consumer batch queue
// (owner, 2026-12-05: "a Concurrent atomic lock-free MPSC batch queue. An
// atomic detach-all Treiber stack"). Producers push nodes onto an atomic
// head with a compare-exchange (a Treiber stack); the one consumer takes
// the whole list at once with one atomic exchange of the head to null, and
// reverses it, so a batch reads in push order.
//
// Nodes: intrusive and the caller's. Node has a member `Node* batch_next`
// that the queue alone writes while the node is queued. The queue allocates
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
//   push:  load the head (relaxed); write node.batch_next = head; compare-
//          exchange the head from that value to the node: release on
//          success, relaxed on failure (a failure reloads the head and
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
// Thread: push from any thread; take() and the Batch it returns from the one
// consumer thread only; empty() from any thread, as a hint.

#include "stxlib/types.hpp"

namespace stxlib::detail {

// ic: stxlib::detail::BatchQueue: generated from include/stxlib/batch_queue.ic.toml by tools/ic_declarations.py; edit
// ic: the declaration, not these lines. Thread: any, unless a call says otherwise.
template <typename Node>
class BatchQueue final {
public:
    // A taken batch, in push order: the consumer's, single-threaded.
    class Batch final {
    public:
        Batch() noexcept = default;
        explicit Batch(Node* const first) noexcept : next_(first) {}
        // The next node and its ownership, or null at the end. The node's
        // batch_next is the queue's no longer (nulled here), so the caller
        // may push it again or return it to its pool.
        [[nodiscard]] Node* next() noexcept {
            Node* const node = next_;
            if (node != nullptr) {
                next_ = (*node).batch_next;
                (*node).batch_next = nullptr;
            }
            return node;
        }
        [[nodiscard]] bool exhausted() const noexcept { return next_ == nullptr; }

    private:
        Node* next_{};
    };

    constexpr BatchQueue() noexcept = default;
    BatchQueue(const BatchQueue&) = delete;
    BatchQueue& operator=(const BatchQueue&) = delete;
    BatchQueue(BatchQueue&&) = delete;
    BatchQueue& operator=(BatchQueue&&) = delete;

    // Queues `node` (any thread). Returns true when the queue was empty
    // just before (the push a waiting consumer should be woken for: later
    // pushes before the next take find it non-empty).
    // ic: Returns bool. Transfers the node from caller to queue.
    bool push(Node& node) noexcept {
        Node* expected = __atomic_load_n(&head_, __ATOMIC_RELAXED);
        while (true) {
            node.batch_next = expected;
            const bool placed = __atomic_compare_exchange_n(&head_, &expected, &node, true, __ATOMIC_RELEASE,
                                                            __ATOMIC_RELAXED);
            if (placed) break;
        }
        const bool was_empty = expected == nullptr;
        return was_empty;
    }

    // Takes every queued node at once (the consumer thread only), in push
    // order. An empty queue gives an empty batch.
    // ic: Returns Batch. Transfers every queued node from queue to caller.
    [[nodiscard]] Batch take() noexcept {
        Node* taken = __atomic_exchange_n(&head_, static_cast<Node*>(nullptr), __ATOMIC_ACQUIRE);
        // The stack is newest first: reverse it, privately.
        Node* ordered = nullptr;
        while (taken != nullptr) {
            Node* const following = (*taken).batch_next;
            (*taken).batch_next = ordered;
            ordered = taken;
            taken = following;
        }
        const Batch batch(ordered);
        return batch;
    }

    // Whether the queue held nothing when looked at: a hint, true or false
    // a moment later. The consumer's own take() is the only exact answer.
    // ic: Returns bool.
    [[nodiscard]] bool empty() const noexcept {
        const Node* const head = __atomic_load_n(&head_, __ATOMIC_RELAXED);
        return head == nullptr;
    }

private:
    Node* head_{};
};

} // namespace stxlib::detail
