#pragma once

// BatchList<Element>: a single-threaded work list that is drained in
// batches (owner, 2026-12-05: "for single threaded use, a vector swap").
//
// Why: a work list walked while the work it lists adds to it is the shape
// of GUI.Forms' security audit H1 (2026-12-05): a settle walked its damage
// list with iterators while the damage it placed appended to the same
// vector, which reallocated under the walk. A BatchList has no begin(),
// end() or indexing: it is read only by handing over what was listed so
// far, as one batch, while an empty list takes the work that batch adds.
// Pushes go to the other buffer, so no push can move the batch being read.
//
// Two ways to drain; a list uses one of them:
// - front() and pop_front() drain in rounds until empty: front() is the
//   next element of the current batch, and once that batch is used up it
//   takes the next one, so work pushed while a batch is drained is drained
//   after it, in the same loop. An element stays the front until
//   pop_front(), so work that fails (an exception, a refusal) and leaves it
//   unpopped finds it again on the next drain, and loses nothing:
//
//       while (const Element* const next = list.front()) {
//           work(*next);
//           list.pop_front(next);
//       }
//
//   pop_front names the front it pops, so popping one front twice, or a
//   front of a batch since ended, pops nothing (state-machine audit H3).
//
// - take() hands over everything pushed since the last take() as a View,
//   for a consumer that reads its batch more than once.
//
// Storage: two Vectors (vector.hpp), the incoming one and the draining one.
// Taking a batch empties the draining vector (keeping its capacity), makes
// it the incoming one, and hands over the old incoming one. Once both have
// grown to the list's working size, a cycle of pushes and drains allocates
// nothing.
//
// Borrows: a View take() returns, and an element front() returns, stay
// valid until the next take(), the front() or pop_front() that moves to a
// new batch, discard_batch(), reserve(), a move from the list or its
// destruction. push() and reserve_incoming() never end them: they touch
// only the incoming vector.
//
// Failure (D8 = a): push and reserve return the vector's OperationStatus;
// a refused push leaves the list as it was. Nothing throws.
//
// Thread: owner. A list shared across threads is a BatchQueue
// (batch_queue.hpp).

#include "stxlib/result.hpp"
#include "stxlib/types.hpp"
#include "stxlib/vector.hpp"
#include "stxlib/view.hpp"

namespace stxlib::detail {

template <typename Element>
class BatchList final {
public:
    BatchList() noexcept = default;
    BatchList(const BatchList&) = delete;
    BatchList& operator=(const BatchList&) = delete;
    BatchList(BatchList&&) noexcept = default;
    BatchList& operator=(BatchList&&) noexcept = default;

    // Lists `element` after every element pushed before it.
    [[nodiscard]] OperationStatus push(Element&& element) noexcept {
        const OperationStatus pushed = buffers_[incoming_].push(static_cast<Element&&>(element));
        return pushed;
    }
    [[nodiscard]] OperationStatus push_copy(const Element& element) noexcept {
        const OperationStatus pushed = buffers_[incoming_].push_copy(element);
        return pushed;
    }

    // Whether nothing is left to drain: nothing pushed since the last batch
    // was taken, and that batch's elements all popped (a batch take()
    // handed out counts as the consumer's).
    [[nodiscard]] bool empty() const noexcept {
        const bool drained = cursor_ >= buffers_[1U - incoming_].count();
        const bool result = drained && buffers_[incoming_].empty();
        return result;
    }
    // The elements pushed since the last batch was taken.
    [[nodiscard]] usize pending_count() const noexcept { return buffers_[incoming_].count(); }

    // The next element to drain, or null when the list is empty. When the
    // current batch is used up, takes the next one first.
    [[nodiscard]] const Element* front() & noexcept {
        if (cursor_ >= buffers_[1U - incoming_].count()) {
            if (buffers_[incoming_].empty()) return nullptr;
            static_cast<void>(take());
            cursor_ = 0;
        }
        const Element* const next = &buffers_[1U - incoming_].view()[cursor_];
        return next;
    }
    const Element* front() && = delete;
    // Marks `popped` drained when it is the current front (what front()
    // returned, with no pop, take or discard since); otherwise nothing.
    void pop_front(const Element* const popped) noexcept {
        const View<Element> batch = buffers_[1U - incoming_].view();
        if (cursor_ < batch.count() && popped == &batch[cursor_]) ++cursor_;
    }

    // Hands over every element pushed since the last take(), in push order,
    // and starts an empty incoming list. Ends the previous batch, and any
    // element of it front() returned and pop_front() did not pass.
    [[nodiscard]] View<Element> take() & noexcept {
        const u32 drained = incoming_;
        incoming_ = static_cast<u32>(1U - incoming_);
        buffers_[incoming_].clear();
        const View<Element> batch = buffers_[drained].view();
        cursor_ = batch.count();
        return batch;
    }
    View<Element> take() && = delete;

    // Ends the current batch (its elements are destroyed); the incoming
    // list is kept. For a batch whose elements own resources the consumer
    // wants back before the next take.
    void discard_batch() noexcept {
        buffers_[1U - incoming_].clear();
        cursor_ = 0;
    }

    // Drops what was pushed since the last batch was taken, keeping the
    // capacity.
    void discard_pending() noexcept { buffers_[incoming_].clear(); }

    // Grows the incoming buffer to hold `wanted` elements, so that the
    // pushes up to that many before the next take allocate nothing. Never
    // ends the current batch: callable while it is read.
    [[nodiscard]] OperationStatus reserve_incoming(const usize wanted) noexcept {
        const OperationStatus reserved = buffers_[incoming_].reserve(wanted);
        return reserved;
    }
    // Grows both buffers to hold `wanted` elements each, so that pushes up
    // to that many between two takes allocate nothing. Ends the current
    // batch's View when the draining buffer moves, so never call it while a
    // batch is read (reserve_incoming is the form for that). A refusal
    // leaves both buffers as they were, or the first grown and the second
    // as it was; neither loses an element.
    [[nodiscard]] OperationStatus reserve(const usize wanted) noexcept {
        const OperationStatus first = buffers_[0].reserve(wanted);
        if (!first.succeeded()) return first;
        const OperationStatus second = buffers_[1].reserve(wanted);
        return second;
    }
    // The smaller buffer's capacity: pushes up to this many between two
    // takes allocate nothing.
    [[nodiscard]] usize capacity() const noexcept {
        const usize first = buffers_[0].capacity();
        const usize second = buffers_[1].capacity();
        const usize result = first < second ? first : second;
        return result;
    }

private:
    Vector<Element> buffers_[2]{};
    // The buffer pushes go to (0 or 1); the other holds the current batch.
    u32 incoming_{0U};
    // The current batch's elements before this index are drained.
    usize cursor_{0};
};

} // namespace stxlib::detail
