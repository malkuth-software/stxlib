#pragma once

// InlineVector<Element, Capacity>: a sequence of at most Capacity elements
// held inline (in the object, so on the stack for a local), with its count
// private. It is the one form for "a fixed array and a count beside it":
// a store can only append at the count, and the append refuses when the
// sequence is full, so no write can pass the storage and no caller writes a
// guard of its own (the canary-free design, notes integrity
// GUI_FORMS_CANARY_FREE.md, fix 2). Nothing allocates.
//
// Semantics:
// - copyable and movable as a value (the implicit copy and move: every
//   slot is copied, the count with them), so it can be a member of a value
//   type; comparison (operator==) compares counts, then the live elements in
//   order with Element's own operator==;
// - push appends a copy (or a move) and returns false, the sequence
//   unchanged, when it is full;
// - the slots past the count hold default-constructed elements: truncate,
//   remove_last and clear assign Element{} to the slots they end, so a
//   resource an element held is released then, not at destruction.
//
// Elements: default-constructible and move-assignable without throwing;
// push of a copy also needs a copy assignment that does not throw (an
// element owning text, such as std::string, is pushed by move). Copying the
// sequence copies its elements, and throws only if their copy does.
//
// Borrows: view(), mutable_view(), begin() and end() borrow from the
// sequence. They stay valid while it lives and is not moved from; a removal
// leaves a borrowed pointer to an ended slot pointing at a default element.
//
// Reads: through the views (View::operator[] checks its bound as every view
// does) or by iteration; there is no unchecked index on the sequence itself.

#include "stxlib/types.hpp"
#include "stxlib/view.hpp"

namespace stxlib {

template <typename Element, usize Capacity>
class InlineVector final {
    static_assert(Capacity > 0, "InlineVector: Capacity must be at least 1");
    static_assert(__is_nothrow_constructible(Element), "InlineVector's Element must be nothrow default constructible");
    static_assert(__is_nothrow_assignable(Element&, Element&&), "InlineVector's Element must be nothrow move assignable");

public:
    constexpr InlineVector() noexcept = default;

    [[nodiscard]] static constexpr usize capacity() noexcept { return Capacity; }
    [[nodiscard]] constexpr usize count() const noexcept { return count_; }
    [[nodiscard]] constexpr bool empty() const noexcept { return count_ == 0; }
    [[nodiscard]] constexpr bool full() const noexcept { return count_ == Capacity; }

    // Appends `element`; false, nothing changed, when full.
    [[nodiscard]] constexpr bool push(const Element& element) noexcept
        requires(__is_nothrow_assignable(Element&, const Element&))
    {
        if (count_ == Capacity) return false;
        slots_[count_] = element;
        count_ = count_ + 1U;
        return true;
    }
    [[nodiscard]] constexpr bool push(Element&& element) noexcept {
        if (count_ == Capacity) return false;
        slots_[count_] = static_cast<Element&&>(element);
        count_ = count_ + 1U;
        return true;
    }

    // Ends the last element; nothing when empty.
    constexpr void remove_last() noexcept {
        if (count_ == 0) return;
        count_ = count_ - 1U;
        slots_[count_] = Element{};
    }
    // Ends the elements from `length` on; nothing when length >= count().
    constexpr void truncate(const usize length) noexcept {
        while (count_ > length) remove_last();
    }
    constexpr void clear() noexcept { truncate(0); }

    // The last element, or null when empty: a stack's top.
    [[nodiscard]] constexpr Element* last() & noexcept { return count_ == 0 ? nullptr : slots_ + (count_ - 1U); }
    [[nodiscard]] constexpr const Element* last() const& noexcept {
        return count_ == 0 ? nullptr : slots_ + (count_ - 1U);
    }
    const Element* last() const&& = delete;
    // The last `length` elements, first to last; empty when fewer are live.
    [[nodiscard]] constexpr MutableView<Element> tail(const usize length) & noexcept {
        if (length > count_) return MutableView<Element>{};
        const MutableView<Element> result(slots_ + (count_ - length), length);
        return result;
    }

    // The live elements, first to last.
    [[nodiscard]] constexpr View<Element> view() const& noexcept {
        const View<Element> result(slots_, count_);
        return result;
    }
    View<Element> view() const&& = delete;
    [[nodiscard]] constexpr MutableView<Element> mutable_view() & noexcept {
        const MutableView<Element> result(slots_, count_);
        return result;
    }

    [[nodiscard]] constexpr Element* begin() & noexcept { return slots_; }
    [[nodiscard]] constexpr Element* end() & noexcept { return slots_ + count_; }
    [[nodiscard]] constexpr const Element* begin() const& noexcept { return slots_; }
    [[nodiscard]] constexpr const Element* end() const& noexcept { return slots_ + count_; }
    const Element* begin() const&& = delete;
    const Element* end() const&& = delete;

    [[nodiscard]] friend constexpr bool operator==(const InlineVector& left, const InlineVector& right) noexcept {
        if (left.count_ != right.count_) return false;
        for (usize index = 0; index < left.count_; ++index) {
            if (!(left.slots_[index] == right.slots_[index])) return false;
        }
        return true;
    }

private:
    // slots_[0, count_) are live; the rest hold Element{}.
    Element slots_[Capacity]{};
    usize count_{0};
};

} // namespace stxlib
