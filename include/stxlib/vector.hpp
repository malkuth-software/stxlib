#pragma once

// Vector<Element>: an owned, growable, contiguous array on STXlib's
// allocator, the owned vocabulary's replacement for std::vector at a public
// surface (owner, D15 before 1.0, notes decisions/2026-11-15-roadmap-choices.md).
//
// Semantics (D8 = a, as answered): every operation that allocates returns a
// OperationStatus or an OperationResult, and a refused allocation is the named failure
// out_of_memory (or limit_exceeded when the size is not representable) with
// the vector unchanged: same elements, same order, same capacity, and an
// argument passed by rvalue reference not moved from. Nothing throws. The
// one exception to reporting is the ordinary copy (the copy constructor and
// copy assignment, owner 2026-11-16, notes decisions/2026-11-16-
// vocabulary-copy.md: "copying is simply creating a new string and setting
// its contents to the content of the old string", "that's an allocation
// problem, not a copy problem"): a copy has no result to carry a failure,
// so an allocation it cannot have goes to the allocator's policy, which
// fails fast (take_or_fail_fast, the out_of_memory record of copy_of).
// copy() and copy_of() report exhaustion for callers that handle it.
//
// Elements: any type whose move constructor and destructor cannot throw
// (checked below). Elements are relocated by move construction followed by
// destruction, or by memcpy and memmove when Element relocates trivially
// (trivially copyable, or declared by TrivialRelocation; see
// trivial_relocation.hpp). Otherwise insert and erase shift by move
// assignment when Element has a nothrow one, and otherwise by construction
// and destruction, so an element type needs no assignment operator. Copying operations (the copy
// constructor and copy assignment, copy, copy_of, push_copy, append_copies)
// additionally need a non-throwing copy constructor. The copy constructor
// and copy assignment are declared for every Element (as std::vector's
// are, so a type that holds a Vector of itself stays declarable) and check
// that requirement where they are instantiated.
//
// Layout (defined here, the same on every host): a pointer to the first
// element, the count of live elements, then the capacity, in elements. The
// empty vector holds a null pointer and allocates nothing.
//
// Borrows: view(), mutable_view(), operator[], begin() and end() borrow from
// the vector. They stay valid until an operation that may reallocate
// (reserve, push, push_copy, emplace, insert, resize, append_copies), one
// that ends the element's lifetime (erase, remove_last, truncate, clear,
// release), a move from the vector, or its destruction. Indexing never
// grows the vector.
//
// Dead slots (sanitizer audit 2026-12-10, slot poisoning): in an
// AddressSanitizer build the spare capacity, every slot from count() to
// capacity(), is poisoned (stxlib/detail/poison.hpp), so a read or write
// through a borrow that outlived a removal (a pointer to a removed last
// element, end() dereferenced) is reported at the access, although the
// block is still allocated. Each operation that changes the count or the
// block opens the spare capacity for its own writes and poisons it again on
// every exit (SpareSeal); release opens the whole block before freeing it.
// Other builds compile none of it.
//
// Comparison: operator== compares counts, then elements with Element's own
// operator== in order. For floating-point elements that is IEEE equality:
// a NaN element makes two vectors unequal, and +0 equals -0.
//
// Early exits (owner, 2026-11-15, notes decisions/2026-11-15-early-exit-
// integrity.md): Element's constructors, destructor, assignment and
// operator== are the consumer's code, so each call to them is a possible
// early exit. The form used at each call:
// - growth (reserve, push, push_copy, emplace, insert, append_copies,
//   resize past the capacity): form 1. New elements and copies are built in
//   the new block, and the old elements moved into it, while the vector
//   still owns its old block whole; the vector adopts the new block only
//   when it is complete, and only then destroys the moved-from old
//   elements, which are no longer its own. An early exit leaks the
//   unfinished block, never corrupts the vector;
// - appending within the capacity (push, push_copy, emplace,
//   append_copies, resize): form 1. The count rises after each
//   construction, so a slot is counted only once it is live;
// - removal (truncate, clear, release, remove_last, take_last): form 1.
//   The count falls before each destructor call, so a slot is uncounted
//   before its element ends;
// - insert before the end and erase, when Element relocates trivially:
//   form 1. The count first drops to the insertion or erasure point, so the
//   shifted tail is uncounted while it moves; insert builds the new element
//   and erase destroys the erased ones in uncounted slots, and the count is
//   restored after the move. An early exit leaks the tail, never counts a
//   slot twice;
// - insert before the end and erase, when Element is nothrow move
//   assignable (and does not relocate trivially): form 1. Elements shift by move assignment, so every counted
//   slot stays a live element at every call; in insert the moved-out
//   argument held in a local is all an early exit can lose (a leak);
// - insert before the end and erase, when Element has no nothrow move
//   assignment (none, or one that can throw): the shift by construction
//   and destruction leaves one counted slot dead between two calls, which
//   is not safe to observe. These sites rely on the noexcept boundary:
//   Element's move constructor and destructor are required noexcept, so an
//   exception or forced unwind leaving one ends the process
//   (std::terminate). The owner accepted this on 2026-11-15 (notes
//   decisions/2026-11-15-thread-local-exit-safety.md, "Vector's in-place
//   moves"). It fits rule 1 as reworded, "termination frees nothing
//   twice": termination releases none of our state, the operating system
//   reclaims it, so the dead slot is never destroyed or freed. A longjmp
//   across these frames is undefined behaviour in C++ and is not defended;
// - operator== and the queries: no change of state, form 1;
// - the allocation path (detail::vocabulary_allocate, _allocate_at_least,
//   _resize_in_place and _release, then memory's) is STXlib's and never
//   unwinds; exhaustion is the out_of_memory result.
//
// Growth (memory.hpp, "Growth"): a vector that needs more room first asks
// its block to grow where it lies (memory::resize_in_place), which moves
// nothing, so no element is relocated and a borrow of an argument stays
// valid; only when the block cannot grow does it take a new one with
// memory::allocate_at_least and relocate. The capacity is then every whole
// element the block's usable bytes hold, at least the growth policy's
// (detail::grown_capacity). A copy (copy_of, copy, the copy constructor
// and assignment) allocates exactly its count.

#include "stxlib/detail/construct.hpp"
#include "stxlib/detail/growth.hpp"
#include "stxlib/detail/poison.hpp"
#include "stxlib/detail/ic/vector_checks.hpp"
#include "stxlib/detail/vocabulary_allocation.hpp"
#include "stxlib/error.hpp"
#include "stxlib/fallible_copy.hpp"
#include "stxlib/fail_fast.hpp"
#include "stxlib/require.hpp"
#include "stxlib/result.hpp"
#include "stxlib/trivial_relocation.hpp"
#include "stxlib/types.hpp"
#include "stxlib/view.hpp"

namespace stxlib {

// ic: stxlib::Vector: generated from include/stxlib/vector.ic.toml by tools/ic_declarations.py; edit the declaration,
// ic: not these lines. Thread: owner, unless a call says otherwise.
template <typename Element>
class Vector final {
    // Element may be incomplete where Vector<Element> is named (a tree node
    // holding its children: struct Node { Vector<Node> children; }), so
    // nothing at class scope asks about Element: the requirements on it are
    // checked in the destructor, which every vector object reaches, and the
    // assignability question is a function, evaluated where it is used.
    static constexpr void check_element() noexcept {
        static_assert(__is_nothrow_constructible(Element, Element&&),
                      "Vector's Element must be nothrow move constructible (relocation has no failure path)");
        static_assert(detail::nothrow_destructible<Element>, "Vector's Element must be nothrow destructible");
    }

    static constexpr void check_copyable() noexcept {
        static_assert(__is_nothrow_constructible(Element, const Element&),
                      "copying a Vector needs Element's nothrow copy constructor");
    }

    // Whether insert and erase can shift by move assignment (form 1, above).
    [[nodiscard]] static constexpr bool assignable() noexcept {
        const bool result = __is_nothrow_assignable(Element&, Element&&);
        return result;
    }

public:
    // The empty vector: no storage.
    constexpr Vector() noexcept = default;

    // An empty vector with room for `room` elements. Fails with
    // limit_exceeded when the byte size is not representable, out_of_memory
    // when the allocator refuses. Zero yields the empty vector.
    // ic: Fails limit_exceeded (room elements' bytes are not representable), unchanged; out_of_memory (the allocator
    // ic: refuses), unchanged. Returns Vector, owned by the caller.
    [[nodiscard]] static OperationResult<Vector> with_capacity(const usize room) noexcept {
        Vector result;
        const OperationStatus reserved = result.reserve(room);
        if (reserved.failed()) return OperationResult<Vector>::failure(*reserved.error());
        return OperationResult<Vector>::success(static_cast<Vector&&>(result));
    }

    // A vector holding copies of `elements`, with capacity exactly their
    // count (an exact allocation, not the growth policy; security audit
    // 2026-11-15, A-stxlib-include-01-F4). `elements` may borrow from any
    // storage, another vector included. Fails with limit_exceeded when the
    // byte size is not representable, out_of_memory when the allocator
    // refuses.
    // ic: Fails limit_exceeded (the elements' bytes are not representable), unchanged; out_of_memory (the allocator
    // ic: refuses), unchanged. Returns Vector, owned by the caller.
    [[nodiscard]] static OperationResult<Vector> copy_of(const View<Element> elements) noexcept {
        const usize count = elements.count();
        Vector result;
        if (count == 0) return OperationResult<Vector>::success(static_cast<Vector&&>(result));
        if (count > usize_max / sizeof(Element)) {
            return OperationResult<Vector>::failure(not_representable("stxlib.vector.copy_of"));
        }
        Element* const block = allocate_block(count);
        if (block == nullptr) return OperationResult<Vector>::failure(exhausted("stxlib.vector.copy_of"));
        result.elements_ = block;
        result.capacity_ = count;
        result.construct_copies(result.elements_, elements);
        result.count_ = count;
        return OperationResult<Vector>::success(static_cast<Vector&&>(result));
    }

    // A named copy of this vector (capacity exactly its count).
    // ic: Fails limit_exceeded (the bytes are not representable), unchanged; out_of_memory (the allocator refuses),
    // ic: unchanged. Returns Vector, owned by the caller.
    [[nodiscard]] OperationResult<Vector> copy() const noexcept {
        OperationResult<Vector> result = copy_of(view());
        return result;
    }

    // The ordinary copy: copies of other's elements, capacity exactly their
    // count. An allocation the copy cannot have ends the process through
    // fail_fast with copy_of's out_of_memory or limit_exceeded record (see
    // "Semantics"); copy() reports it instead.
    Vector(const Vector& other) noexcept : Vector(take_or_fail_fast(other.copy())) { check_copyable(); }

    // Copy assignment: the copy is built whole first (it may fail fast,
    // leaving this vector as it was), then taken by the move assignment,
    // which releases the old elements only after this vector holds the new
    // ones (form 1). Safe when other is this vector, or lives inside one of
    // its elements: other is read completely before anything is released.
    Vector& operator=(const Vector& other) noexcept {
        check_copyable();
        if (this == &other) return *this;
        Vector made = take_or_fail_fast(other.copy());
        *this = static_cast<Vector&&>(made);
        return *this;
    }

    // Takes other's storage; other is the empty vector.
    Vector(Vector&& other) noexcept : elements_(other.elements_), count_(other.count_), capacity_(other.capacity_) {
        other.elements_ = nullptr;
        other.count_ = 0;
        other.capacity_ = 0;
    }

    // Takes other's storage, then destroys this vector's old elements and
    // frees its old storage; other is the empty vector. Self-assignment
    // changes nothing. The source is taken first because it may live inside
    // an element being destroyed (`node.children =
    // move(node.children[0].children)`; security audit 2026-11-15,
    // A-stxlib-include-01-F2). Both vectors hold their new storage before
    // any old element's destructor runs (form 1).
    Vector& operator=(Vector&& other) noexcept {
        if (this == &other) return *this;
        Element* const elements = other.elements_;
        const usize count = other.count_;
        const usize capacity = other.capacity_;
        other.elements_ = nullptr;
        other.count_ = 0;
        other.capacity_ = 0;
        Vector previous;
        previous.elements_ = elements_;
        previous.count_ = count_;
        previous.capacity_ = capacity_;
        elements_ = elements;
        count_ = count;
        capacity_ = capacity;
        previous.release();
        return *this;
    }

    ~Vector() {
        check_element();
        release();
    }

    // ---- queries ----------------------------------------------------------

    [[nodiscard]] usize count() const noexcept { return count_; }
    [[nodiscard]] bool empty() const noexcept { return count_ == 0; }
    [[nodiscard]] usize capacity() const noexcept { return capacity_; }

    // The live elements, borrowed (see "Borrows" above).
    // ic: Returns a borrow of the object, valid until a call that may reallocate or end an element, a move from the
    // ic: vector or its destruction.
    [[nodiscard]] View<Element> view() const& noexcept {
        const View<Element> result(elements_, count_);
        return result;
    }
    View<Element> view() const&& = delete;
    // ic: Returns a borrow of the object, valid until a call that may reallocate or end an element, a move from the
    // ic: vector or its destruction.
    [[nodiscard]] MutableView<Element> mutable_view() & noexcept {
        const MutableView<Element> result(elements_, count_);
        return result;
    }
    MutableView<Element> mutable_view() && = delete;

    // Requirement: index < count().
    // ic: Requires index < count, else requirement ("Vector: index out of range"). Returns a borrow of the object,
    // ic: valid until a call that may reallocate or end the element.
    [[nodiscard]] Element& operator[](const usize index) & noexcept {
        STXLIB_REQUIRE(detail::ic::vector::admits_element_index(index, count_), detail::ic::vector::element_index_message);
        return elements_[index];
    }
    [[nodiscard]] const Element& operator[](const usize index) const& noexcept {
        STXLIB_REQUIRE(detail::ic::vector::admits_element_index(index, count_), detail::ic::vector::element_index_message);
        return elements_[index];
    }
    Element& operator[](usize index) && = delete;

    // Requirement: not empty().
    // ic: Requires count != 0, else requirement ("Vector::first_element: the vector is empty"). Returns a borrow of the
    // ic: object, valid until a call that may reallocate or end the element.
    [[nodiscard]] Element& first_element() & noexcept {
        STXLIB_REQUIRE(detail::ic::vector::admits_first_element(count_), detail::ic::vector::first_element_message);
        return elements_[0];
    }
    [[nodiscard]] const Element& first_element() const& noexcept {
        STXLIB_REQUIRE(detail::ic::vector::admits_first_element(count_), detail::ic::vector::first_element_message);
        return elements_[0];
    }
    // ic: Requires count != 0, else requirement ("Vector::last_element: the vector is empty"). Returns a borrow of the
    // ic: object, valid until a call that may reallocate or end the element.
    [[nodiscard]] Element& last_element() & noexcept {
        STXLIB_REQUIRE(detail::ic::vector::admits_last_element(count_), detail::ic::vector::last_element_message);
        return elements_[count_ - 1];
    }
    [[nodiscard]] const Element& last_element() const& noexcept {
        STXLIB_REQUIRE(detail::ic::vector::admits_last_element(count_), detail::ic::vector::last_element_message);
        return elements_[count_ - 1];
    }

    // For a range-based for over the live elements; borrowed like view().
    [[nodiscard]] Element* begin() & noexcept { return elements_; }
    [[nodiscard]] Element* end() & noexcept { return elements_ + count_; }
    [[nodiscard]] const Element* begin() const& noexcept { return elements_; }
    [[nodiscard]] const Element* end() const& noexcept { return elements_ + count_; }

    // ---- growth -----------------------------------------------------------

    // Room for at least `wanted` elements; the elements keep their values and
    // order. Failure (limit_exceeded, out_of_memory) changes nothing.
    // ic: Fails limit_exceeded (wanted elements' bytes are not representable), unchanged; out_of_memory (the allocator
    // ic: refuses), unchanged.
    [[nodiscard]] OperationStatus reserve(const usize wanted) noexcept {
        if (wanted <= capacity_) return OperationStatus::success();
        const SpareSeal seal(*this);
        const usize next = detail::grown_capacity<usize>(capacity_, wanted, sizeof(Element));
        if (next == 0) return OperationStatus::failure(not_representable("stxlib.vector.reserve"));
        if (grow_in_place(next)) return OperationStatus::success();
        usize room = 0;
        Element* const block = allocate_block_at_least(next, room);
        if (block == nullptr) return OperationStatus::failure(exhausted("stxlib.vector.reserve"));
        move_into(block, elements_, count_);
        adopt_block(block, room, count_);
        return OperationStatus::success();
    }

    // Appends `element`, moving from it. Failure changes nothing and leaves
    // `element` not moved from. `element` may be an element of this vector.
    // ic: Fails limit_exceeded (the grown capacity is not representable), unchanged; out_of_memory (the allocator
    // ic: refuses; element is not moved from), unchanged.
    [[nodiscard]] OperationStatus push(Element&& element) noexcept {
        const SpareSeal seal(*this);
        if (count_ < capacity_) {
            detail::construct<Element>(elements_ + count_, static_cast<Element&&>(element));
        } else {
            const OperationStatus grown = grow_appending("stxlib.vector.push", static_cast<Element&&>(element));
            if (grown.failed()) return grown;
        }
        count_ = count_ + 1;
        return OperationStatus::success();
    }

    // Appends a copy of `element`, which may be an element of this vector.
    // Failure changes nothing.
    // ic: Fails limit_exceeded (the grown capacity is not representable), unchanged; out_of_memory (the allocator
    // ic: refuses), unchanged.
    [[nodiscard]] OperationStatus push_copy(const Element& element) noexcept {
        static_assert(__is_nothrow_constructible(Element, const Element&),
                      "Vector::push_copy needs a nothrow copy constructor");
        const SpareSeal seal(*this);
        if (count_ < capacity_) {
            detail::construct<Element>(elements_ + count_, element);
        } else {
            const OperationStatus grown = grow_appending("stxlib.vector.push_copy", element);
            if (grown.failed()) return grown;
        }
        count_ = count_ + 1;
        return OperationStatus::success();
    }

    // Appends an element constructed in place from `arguments` (forwarded).
    // Failure changes nothing and constructs nothing. An argument may refer
    // into this vector (`emplace(vector[0])`): when the vector grows, the
    // element is built in the new block while the old storage is still
    // live, as push_copy does (security audit 2026-11-15,
    // A-stxlib-include-01-F3).
    // ic: Fails limit_exceeded (the grown capacity is not representable), unchanged; out_of_memory (the allocator
    // ic: refuses; nothing is constructed), unchanged.
    template <typename... Arguments>
    [[nodiscard]] OperationStatus emplace(Arguments&&... arguments) noexcept {
        static_assert(__is_nothrow_constructible(Element, Arguments&&...),
                      "Vector::emplace needs a nothrow constructor for these arguments");
        const SpareSeal seal(*this);
        if (count_ < capacity_) {
            detail::construct<Element>(elements_ + count_, static_cast<Arguments&&>(arguments)...);
        } else {
            const OperationStatus grown = grow_holding_last("stxlib.vector.emplace", static_cast<Arguments&&>(arguments)...);
            if (grown.failed()) return grown;
        }
        count_ = count_ + 1;
        return OperationStatus::success();
    }

    // Inserts `element` before position `index` (count() appends), moving
    // from it; later elements move up one place. Failure changes nothing
    // and leaves `element` not moved from. `element` may be an element of
    // this vector. Requirement: index <= count().
    // ic: Requires index <= count, else requirement ("Vector::insert: index out of range"). Fails limit_exceeded (the
    // ic: grown capacity is not representable), unchanged; out_of_memory (the allocator refuses; element is not moved
    // ic: from), unchanged.
    [[nodiscard]] OperationStatus insert(const usize index, Element&& element) noexcept {
        STXLIB_REQUIRE(detail::ic::vector::admits_insert_index(index, count_), detail::ic::vector::insert_index_message);
        const OperationStatus result = insert_moved(index, element, "stxlib.vector.insert");
        return result;
    }

    // Appends copies of `elements`, which may borrow from this vector.
    // Failure changes nothing.
    // ic: Fails limit_exceeded (the grown capacity is not representable), unchanged; out_of_memory (the allocator
    // ic: refuses), unchanged.
    [[nodiscard]] OperationStatus append_copies(const View<Element> elements) noexcept {
        static_assert(__is_nothrow_constructible(Element, const Element&),
                      "Vector::append_copies needs a nothrow copy constructor");
        const usize added = elements.count();
        if (added == 0) return OperationStatus::success();
        if (added > usize_max - count_) {
            return OperationStatus::failure(not_representable("stxlib.vector.append_copies"));
        }
        const usize wanted = count_ + added;
        const SpareSeal seal(*this);
        if (wanted <= capacity_) {
            // The source is live elements or foreign storage, never the
            // spare capacity being written. The copies are made with the count
            // in a local and count_ stored once: a store per copy would make
            // every element's store reload count_ and elements_ (copies are
            // nothrow, so no copy can leave a partial count).
            construct_copies(elements_ + count_, elements);
            count_ = wanted;
            return OperationStatus::success();
        }
        const usize next = detail::grown_capacity<usize>(capacity_, wanted, sizeof(Element));
        if (next == 0) return OperationStatus::failure(not_representable("stxlib.vector.append_copies"));
        if (grow_in_place(next)) {
            // Nothing moved: a source inside this vector is still where it
            // was, and live. count_ is stored once, as above.
            construct_copies(elements_ + count_, elements);
            count_ = wanted;
            return OperationStatus::success();
        }
        usize room = 0;
        Element* const block = allocate_block_at_least(next, room);
        if (block == nullptr) return OperationStatus::failure(exhausted("stxlib.vector.append_copies"));
        // Copies first, while a source inside the old storage is still live.
        construct_copies(block + count_, elements);
        move_into(block, elements_, count_);
        adopt_block(block, room, wanted);
        return OperationStatus::success();
    }

    // Exactly `wanted` elements: extra ones are destroyed from the end; new
    // ones are value-initialised (Element(), zero for arithmetic types).
    // Failure changes nothing.
    // ic: Fails limit_exceeded (wanted elements' bytes are not representable), unchanged; out_of_memory (the allocator
    // ic: refuses), unchanged.
    [[nodiscard]] OperationStatus resize(const usize wanted) noexcept {
        static_assert(__is_nothrow_constructible(Element), "Vector::resize needs a nothrow default constructor");
        if (wanted <= count_) {
            truncate(wanted);
            return OperationStatus::success();
        }
        const OperationStatus reserved = reserve(wanted);
        if (reserved.failed()) return reserved;
        // After the reserve, whose own seal poisoned the block it left.
        const SpareSeal seal(*this);
        // The storage and the count in locals, count_ stored once: a store
        // per element would make each construction reload them.
        Element* const first = elements_;
        for (usize at = count_; at < wanted; ++at) {
            detail::construct<Element>(first + at);
        }
        count_ = wanted;
        return OperationStatus::success();
    }

    // ---- removal (never allocates, never fails) ---------------------------

    // Destroys the element at `index`; later elements move down one place.
    // Requirement: index < count().
    // ic: Requires index < count, else requirement ("Vector::erase: index out of range").
    void erase(const usize index) noexcept {
        STXLIB_REQUIRE(detail::ic::vector::admits_erase_index(index, count_), detail::ic::vector::erase_index_message);
        erase_range(index, 1);
    }

    // Destroys elements [first, first + length); later elements move down.
    // Requirement: first <= count() and length <= count() - first.
    // ic: Requires first <= count and length <= count - first, else requirement ("Vector::erase_range: range out of
    // ic: range").
    void erase_range(const usize first, const usize length) noexcept {
        STXLIB_REQUIRE(detail::ic::vector::admits_erase_range(first, length, count_), detail::ic::vector::erase_range_message);
        if (length == 0) return;
        const SpareSeal seal(*this);
        if constexpr (relocates_trivially<Element>) {
            // Form 1: the tail [first + length, count) is uncounted while the
            // erased elements end and it moves down by bytes (relocation).
            const usize previous_count = count_;
            count_ = first;
            for (usize index = first; index < first + length; ++index) {
                detail::destroy(elements_ + index);
            }
            const usize tail = previous_count - first - length;
            if (tail != 0) {
                __builtin_memmove(static_cast<void*>(elements_ + first),
                                  static_cast<const void*>(elements_ + first + length), tail * sizeof(Element));
            }
            count_ = previous_count - length;
        } else if constexpr (assignable()) {
            // Form 1: every counted slot stays live while the tail moves
            // down; then the moved-from tail is truncated.
            for (usize index = first; index + length < count_; ++index) {
                elements_[index] = static_cast<Element&&>(elements_[index + length]);
            }
            truncate(count_ - length);
        } else {
            // The noexcept boundary (header): slots are dead while counted.
            for (usize index = first; index < first + length; ++index) {
                detail::destroy(elements_ + index);
            }
            for (usize index = first + length; index < count_; ++index) {
                detail::construct<Element>(elements_ + index - length, static_cast<Element&&>(elements_[index]));
                detail::destroy(elements_ + index);
            }
            count_ = count_ - length;
        }
    }

    // Moves the last element out and ends its place. Requirement: not empty().
    // ic: Requires count != 0, else requirement ("Vector::take_last: the vector is empty"). Returns Element, owned by
    // ic: the caller.
    [[nodiscard]] Element take_last() noexcept {
        STXLIB_REQUIRE(detail::ic::vector::admits_take_last(count_), detail::ic::vector::take_last_message);
        const SpareSeal seal(*this);
        Element result(static_cast<Element&&>(elements_[count_ - 1]));
        count_ = count_ - 1;
        detail::destroy(elements_ + count_);
        return result;
    }

    // Destroys the last element. Requirement: not empty().
    // ic: Requires count != 0, else requirement ("Vector::remove_last: the vector is empty").
    void remove_last() noexcept {
        STXLIB_REQUIRE(detail::ic::vector::admits_remove_last(count_), detail::ic::vector::remove_last_message);
        const SpareSeal seal(*this);
        count_ = count_ - 1;
        detail::destroy(elements_ + count_);
    }

    // Destroys the elements from `smaller` on, last first. Requirement:
    // smaller <= count().
    // ic: Requires smaller <= count, else requirement ("Vector::truncate: count out of range").
    void truncate(const usize smaller) noexcept {
        STXLIB_REQUIRE(detail::ic::vector::admits_truncate(smaller, count_), detail::ic::vector::truncate_message);
        const SpareSeal seal(*this);
        while (count_ > smaller) {
            count_ = count_ - 1;
            detail::destroy(elements_ + count_);
        }
    }

    // Destroys every element; the capacity remains.
    void clear() noexcept { truncate(0); }

    // Destroys every element and frees the storage: the empty vector.
    void release() noexcept {
        clear();
        // The block goes back to the allocator addressable: clear's seal
        // poisoned all of it.
        detail::unpoison_region(elements_, capacity_ * sizeof(Element));
        detail::vocabulary_release(elements_);
        elements_ = nullptr;
        capacity_ = 0;
    }

    // ---- comparison -------------------------------------------------------

    [[nodiscard]] bool operator==(const Vector& other) const noexcept {
        if (count_ != other.count_) return false;
        for (usize index = 0; index < count_; ++index) {
            const bool same = elements_[index] == other.elements_[index];
            if (!same) return false;
        }
        return true;
    }
    [[nodiscard]] bool operator!=(const Vector& other) const noexcept {
        const bool equal = *this == other;
        return !equal;
    }

private:
    static ErrorRecord not_representable(const Operation operation) noexcept {
        const ErrorRecord result =
            ErrorRecord::make(ErrorKind::limit_exceeded, operation,
                              ErrorDetail{.message = "the element count times the element size is not representable"});
        return result;
    }
    static ErrorRecord exhausted(const Operation operation) noexcept {
        const ErrorRecord result = ErrorRecord::make(ErrorKind::out_of_memory, operation);
        return result;
    }

    // Storage for exactly `room` elements (its byte size is representable),
    // or null when the allocator refuses: a copy's block.
    static Element* allocate_block(const usize room) noexcept {
        void* const block = detail::vocabulary_allocate(room * sizeof(Element), alignof(Element));
        Element* const result = static_cast<Element*>(block);
        return result;
    }

    // Storage for at least `room` elements (its byte size is representable:
    // grown_capacity's result), with `got` set to every whole element the
    // block holds; null and `got` 0 when the allocator refuses.
    static Element* allocate_block_at_least(const usize room, usize& got) noexcept {
        const memory::SizedBlock block = detail::vocabulary_allocate_at_least(room * sizeof(Element), alignof(Element));
        got = block.address != nullptr ? block.bytes / sizeof(Element) : 0;
        Element* const result = static_cast<Element*>(block.address);
        return result;
    }

    // Grows the current block where it lies to room for at least `next`
    // elements (byte size representable). True when it did: the capacity is
    // then every whole element the block holds, no element has moved, and
    // the new spare capacity is open as the caller's seal opened the old.
    // False, with nothing changed, when there is no block or it cannot grow.
    bool grow_in_place(const usize next) noexcept {
        if (elements_ == nullptr) return false;
        const usize bytes = detail::vocabulary_resize_in_place(elements_, next * sizeof(Element));
        if (bytes == 0) return false;
        capacity_ = bytes / sizeof(Element);
        open_spare();
        return true;
    }

    // Move-constructs `length` live elements from `source` into
    // uninitialised `target` (a different block). The sources stay live
    // (moved from) until adopt_block ends them. An Element that relocates
    // trivially is copied by bytes instead, and its sources are abandoned,
    // not ended: adopt_block skips their destructors. Every caller runs
    // adopt_block next, with no consumer code between the two.
    static void move_into(Element* const target, Element* const source, const usize length) noexcept {
        if (length == 0) return;
        if constexpr (relocates_trivially<Element>) {
            __builtin_memcpy(static_cast<void*>(target), static_cast<const void*>(source), length * sizeof(Element));
        } else {
            for (usize index = 0; index < length; ++index) {
                detail::construct<Element>(target + index, static_cast<Element&&>(source[index]));
            }
        }
    }

    // Copy-constructs `source` into uninitialised `target`. The two do not
    // overlap: the target is spare capacity or a new block.
    static void construct_copies(Element* const target, const View<Element> source) noexcept {
        static_assert(__is_nothrow_constructible(Element, const Element&), "copying needs a nothrow copy constructor");
        const usize length = source.count();
        const Element* const from = source.data();
        for (usize index = 0; index < length; ++index) {
            detail::construct<Element>(target + index, from[index]);
        }
    }

    // Adopts the completed `block` holding `live` elements, then ends the
    // old elements (moved from by move_into, no longer the vector's; for an
    // Element that relocates trivially, abandoned bytes whose values now
    // live in `block`) and frees the old storage.
    void adopt_block(Element* const block, const usize room, const usize live) noexcept {
        Element* const previous = elements_;
        const usize previous_count = count_;
        elements_ = block;
        count_ = live;
        capacity_ = room;
        if constexpr (!relocates_trivially<Element>) {
            for (usize index = 0; index < previous_count; ++index) detail::destroy(previous + index);
        }
        detail::vocabulary_release(previous);
    }

    // push's and push_copy's growth. A trivially copyable element is copied
    // here first, on the path that grows: the caller's element then never
    // has its address taken, so a loop of pushes keeps it in a register
    // instead of storing it to the stack at every push. The copy is made
    // while the old storage is live, so an element of this vector is still
    // read correctly.
    template <typename Source>
    OperationStatus grow_appending(const Operation operation, Source&& element) noexcept {
        if constexpr (__is_trivially_copyable(Element)) {
            Element held(static_cast<Source&&>(element));
            const OperationStatus grown = grow_holding_last(operation, static_cast<Element&&>(held));
            return grown;
        } else {
            const OperationStatus grown = grow_holding_last(operation, static_cast<Source&&>(element));
            return grown;
        }
    }

    // The growing half of push, push_copy and emplace. It takes a block for
    // count() + 1 and builds the new element in it from `arguments` while
    // the old storage is still live, since an argument may refer into it.
    // Then it relocates the others and adopts the block, leaving the new
    // element at index count(), constructed but not yet counted: the caller
    // counts it, with the SpareSeal it already holds. Failure changes
    // nothing and constructs nothing.
    //
    // Out of line, and the count left to the caller, so that a caller's
    // loop of appends keeps count_ in a register: when the growth steps or
    // the count's update are inside this call, the compiler reloads count_
    // from memory at every append, a store-to-load round trip per element.
    template <typename... Arguments>
    [[gnu::noinline]] OperationStatus grow_holding_last(const Operation operation, Arguments&&... arguments) noexcept {
        Element* block = nullptr;
        usize next = 0;
        const OperationStatus grown = block_for_one_more(operation, block, next);
        if (grown.failed()) return grown;
        // Grown in place: nothing moved, so an argument referring into the
        // vector is still live where it was.
        if (block == nullptr) {
            detail::construct<Element>(elements_ + count_, static_cast<Arguments&&>(arguments)...);
            return OperationStatus::success();
        }
        detail::construct<Element>(block + count_, static_cast<Arguments&&>(arguments)...);
        move_into(block, elements_, count_);
        adopt_block(block, next, count_);
        return OperationStatus::success();
    }

    // Room for count() + 1, for a caller that builds into it before
    // relocating: the current block grown in place (block null on success,
    // the capacity raised), else a new block of `next` elements. Failure
    // leaves block null and changes nothing.
    OperationStatus block_for_one_more(const Operation operation, Element*& block, usize& next) noexcept {
        if (count_ == usize_max) return OperationStatus::failure(not_representable(operation));
        next = detail::grown_capacity<usize>(capacity_, count_ + 1, sizeof(Element));
        if (next == 0) return OperationStatus::failure(not_representable(operation));
        if (grow_in_place(next)) return OperationStatus::success();
        usize room = 0;
        block = allocate_block_at_least(next, room);
        if (block == nullptr) return OperationStatus::failure(exhausted(operation));
        next = room;
        return OperationStatus::success();
    }

    // Inserts `element` (moved from only on success) at `index`.
    OperationStatus insert_moved(const usize index, Element& element, const Operation operation) noexcept {
        const SpareSeal seal(*this);
        if (count_ == capacity_) {
            Element* block = nullptr;
            usize next = 0;
            const OperationStatus grown = block_for_one_more(operation, block, next);
            if (grown.failed()) return grown;
            if (block != nullptr) {
                // The new element is built first, while `element` (possibly
                // in the old storage) is still live; then the others move
                // around it.
                detail::construct<Element>(block + index, static_cast<Element&&>(element));
                move_into(block, elements_, index);
                move_into(block + index + 1, elements_ + index, count_ - index);
                adopt_block(block, next, count_ + 1);
                return OperationStatus::success();
            }
            // Grown in place: room exists now, as below.
        }
        // Room exists, so nothing can fail now. `element` is moved out first,
        // since the shift below may move or overwrite its place.
        Element held(static_cast<Element&&>(element));
        if (index == count_) {
            detail::construct<Element>(elements_ + count_, static_cast<Element&&>(held));
            count_ = count_ + 1;
            return OperationStatus::success();
        }
        if constexpr (relocates_trivially<Element>) {
            // Form 1: the tail [index, count) is uncounted while it moves up
            // one place by bytes and the new element is built at index.
            const usize previous_count = count_;
            count_ = index;
            __builtin_memmove(static_cast<void*>(elements_ + index + 1), static_cast<const void*>(elements_ + index),
                              (previous_count - index) * sizeof(Element));
            detail::construct<Element>(elements_ + index, static_cast<Element&&>(held));
            count_ = previous_count + 1;
        } else if constexpr (assignable()) {
            // Form 1: the last element is moved into the spare slot and
            // counted, then the rest shift up by assignment, every counted
            // slot live throughout.
            detail::construct<Element>(elements_ + count_, static_cast<Element&&>(elements_[count_ - 1]));
            count_ = count_ + 1;
            for (usize position = count_ - 2; position > index; --position) {
                elements_[position] = static_cast<Element&&>(elements_[position - 1]);
            }
            elements_[index] = static_cast<Element&&>(held);
        } else {
            // The noexcept boundary (header): a slot is dead while counted.
            for (usize position = count_; position > index; --position) {
                detail::construct<Element>(elements_ + position, static_cast<Element&&>(elements_[position - 1]));
                detail::destroy(elements_ + position - 1);
            }
            detail::construct<Element>(elements_ + index, static_cast<Element&&>(held));
            count_ = count_ + 1;
        }
        return OperationStatus::success();
    }

    // The spare capacity [count, capacity) of the current block, opened for
    // the operation's own writes, and poisoned again on every exit from it
    // (an early exit included), for whichever block the vector then holds.
    // Nested seals (resize's reserve, erase_range's truncate) end before
    // their caller writes again or at its last statement.
    void open_spare() noexcept {
        if constexpr (detail::poisoning) {
            if (elements_ != nullptr) detail::unpoison_region(elements_ + count_, (capacity_ - count_) * sizeof(Element));
        }
    }
    void seal_spare() noexcept {
        if constexpr (detail::poisoning) {
            if (elements_ != nullptr) detail::poison_region(elements_ + count_, (capacity_ - count_) * sizeof(Element));
        }
    }
    class SpareSeal final {
    public:
        explicit SpareSeal(Vector& vector) noexcept : vector_(vector) { vector_.open_spare(); }
        SpareSeal(const SpareSeal&) = delete;
        SpareSeal& operator=(const SpareSeal&) = delete;
        SpareSeal(SpareSeal&&) = delete;
        SpareSeal& operator=(SpareSeal&&) = delete;
        ~SpareSeal() { vector_.seal_spare(); }

    private:
        Vector& vector_;
    };

    Element* elements_{nullptr};
    usize count_{0};
    usize capacity_{0};
};

// Vector's reported copy is its named copy(): the vector's own block is
// reported (limit_exceeded, out_of_memory); each element is copied by its
// ordinary nothrow copy, as copy() does. Optional<Vector<Element>>::clone()
// goes through it.
template <typename Element>
struct FallibleCopy<Vector<Element>> {
    static constexpr bool declared = true;
    [[nodiscard]] static OperationResult<Vector<Element>> copy(const Vector<Element>& source) noexcept {
        OperationResult<Vector<Element>> result = source.copy();
        return result;
    }
};

} // namespace stxlib
