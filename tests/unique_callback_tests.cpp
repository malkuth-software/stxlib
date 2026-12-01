// Tests of UniqueCallback (include/stxlib/unique_callback.hpp), the owning,
// move-only callable.
//
// What is exhaustive here, and over which domain (proofs/REPORT.md):
// - unique_callback_model: every sequence of up to `depth` operations
//   (default 3; --depth N) over three callback slots, from three empty
//   slots. The operations: make each of four targets into each slot (two
//   stored inline, one at the buffer's exact size; two on the heap, one
//   just past it), the two heap makes again with the allocation refused,
//   move assignment between every pair of slots (self included), a move
//   construction out of every slot into every slot, reset and a call of
//   every slot. After each operation the slots are compared with a model
//   (presence, the target's retained total, where it lives), and the heap
//   blocks and the tracked targets' lives are counted: no leak, no double
//   destruction, no use of a destroyed target.
// The other cases are checked by case: the inline/heap boundary on both
// sides (size, alignment, trivial relocation), the signatures' const and
// noexcept rules (compile-time refusals, read through `accepts` and
// requires-expressions), bind and from_target, assignment from inside the
// target, and a Vector of callbacks growing by memcpy (every UniqueCallback
// declares TrivialRelocation) with each target destroyed exactly once. A call of an empty callback is a must-end case
// (death_tests.cpp, unique_callback_empty_call).
//
// Run under the address and undefined-behaviour sanitizers with the rest of
// the suite (house style, section 1).

#include "stxlib/boundary.hpp"

#include "test_support.hpp"

#include <cstdlib>
#include <cstring>

namespace {

using stxlib::u64;
using stxlib::usize;

using Callback = stxlib::UniqueCallback<long long(long long)>;

// ---- target lives -----------------------------------------------------------

struct Ledger final {
    long long live{0};
    long long constructed{0};
    long long destroyed{0};
    long long errors{0};
};

Ledger ledger{};

constexpr unsigned alive_mark = 0x5a5a5a5au;

void born() noexcept {
    ledger.live = ledger.live + 1;
    ledger.constructed = ledger.constructed + 1;
}

// ---- the four targets of the model ------------------------------------------
//
// Each adds its step and the argument to its retained total and returns
// the new total, so a call shows that the target is the same object with
// its state retained (a mutable target: the signature is not const).

// 16 bytes, trivially copyable: inline.
struct SmallAdder final {
    long long total;
    long long step;

    long long operator()(const long long argument) noexcept {
        total = total + step + argument;
        return total;
    }
};

// Exactly the buffer's size, trivially copyable: inline.
struct FullAdder final {
    long long total;
    long long step;
    long long padding[2];

    long long operator()(const long long argument) noexcept {
        total = total + step + argument;
        return total;
    }
};

// One word past the buffer, trivially copyable: on the heap.
struct OverAdder final {
    long long total;
    long long step;
    long long padding[3];

    long long operator()(const long long argument) noexcept {
        total = total + step + argument;
        return total;
    }
};

// Small but with a destructor (not trivially relocatable until it says so):
// on the heap. Counts its lives and notices use after destruction.
struct TrackedAdder final {
    long long total;
    long long step;
    unsigned mark;

    TrackedAdder(const long long initial, const long long increment) noexcept
        : total(initial), step(increment), mark(alive_mark) {
        born();
    }
    TrackedAdder(TrackedAdder&& other) noexcept : total(other.total), step(other.step), mark(alive_mark) {
        if (other.mark != alive_mark) ledger.errors = ledger.errors + 1;
        born();
    }
    TrackedAdder(const TrackedAdder&) = delete;
    TrackedAdder& operator=(const TrackedAdder&) = delete;
    TrackedAdder& operator=(TrackedAdder&&) = delete;
    ~TrackedAdder() {
        if (mark != alive_mark) ledger.errors = ledger.errors + 1;
        mark = 0;
        ledger.live = ledger.live - 1;
        ledger.destroyed = ledger.destroyed + 1;
    }

    long long operator()(const long long argument) noexcept {
        if (mark != alive_mark) ledger.errors = ledger.errors + 1;
        total = total + step + argument;
        return total;
    }
};

// TrackedAdder with TrivialRelocation declared: inline although it has a
// destructor (it keeps no pointer to itself).
struct DeclaredAdder final {
    long long total;
    long long step;
    unsigned mark;

    DeclaredAdder(const long long initial, const long long increment) noexcept
        : total(initial), step(increment), mark(alive_mark) {
        born();
    }
    DeclaredAdder(DeclaredAdder&& other) noexcept : total(other.total), step(other.step), mark(alive_mark) {
        if (other.mark != alive_mark) ledger.errors = ledger.errors + 1;
        born();
    }
    DeclaredAdder(const DeclaredAdder&) = delete;
    DeclaredAdder& operator=(const DeclaredAdder&) = delete;
    DeclaredAdder& operator=(DeclaredAdder&&) = delete;
    ~DeclaredAdder() {
        if (mark != alive_mark) ledger.errors = ledger.errors + 1;
        mark = 0;
        ledger.live = ledger.live - 1;
        ledger.destroyed = ledger.destroyed + 1;
    }

    long long operator()(const long long argument) noexcept {
        if (mark != alive_mark) ledger.errors = ledger.errors + 1;
        total = total + step + argument;
        return total;
    }
};

} // namespace

template <>
struct stxlib::TrivialRelocation<DeclaredAdder> {
    static constexpr bool declared = true;
};

namespace {

static_assert(Callback::stores_inline<DeclaredAdder>);
static_assert(stxlib::relocates_trivially<Callback>);
static_assert(stxlib::relocates_trivially<stxlib::UniqueCallback<void() const noexcept>>);
static_assert(Callback::stores_inline<SmallAdder>);
static_assert(Callback::stores_inline<FullAdder>);
static_assert(!Callback::stores_inline<OverAdder>);
static_assert(!Callback::stores_inline<TrackedAdder>);
static_assert(sizeof(FullAdder) == stxlib::unique_callback_buffer_size);
static_assert(sizeof(OverAdder) == stxlib::unique_callback_buffer_size + 8);

// ---- the model --------------------------------------------------------------

enum class TargetKind { none, small, full, over, tracked };

struct ModelSlot final {
    TargetKind kind{TargetKind::none};
    long long total{0};
    long long step{0};
};

constexpr usize slot_count = 3;

struct World final {
    Callback slots[slot_count];
    ModelSlot model[slot_count];
};

enum class OperationKind { make, make_refused, move_assign, move_construct, reset, call };

struct Operation final {
    OperationKind kind{OperationKind::call};
    usize first{0};
    usize second{0};
    TargetKind target{TargetKind::none};
};

[[nodiscard]] bool on_heap(const TargetKind kind) noexcept { return kind == TargetKind::over || kind == TargetKind::tracked; }

// Makes the callback for `kind` with the given step. A refused make leaves
// `made` failed.
[[nodiscard]] stxlib::OperationResult<Callback> make_target(const TargetKind kind, const long long step) {
    if (kind == TargetKind::small) {
        stxlib::OperationResult<Callback> made = Callback::make(SmallAdder{0, step});
        return made;
    }
    if (kind == TargetKind::full) {
        stxlib::OperationResult<Callback> made = Callback::make(FullAdder{0, step, {0, 0}});
        return made;
    }
    if (kind == TargetKind::over) {
        stxlib::OperationResult<Callback> made = Callback::make(OverAdder{0, step, {0, 0, 0}});
        return made;
    }
    TrackedAdder tracked(0, step);
    stxlib::OperationResult<Callback> made = Callback::make(static_cast<TrackedAdder&&>(tracked));
    // A refused make leaves its argument as it was.
    if (made.failed() && (tracked.mark != alive_mark || tracked.step != step)) ledger.errors = ledger.errors + 1;
    return made;
}

long long next_step = 1;

void apply(World& world, const Operation& operation) {
    Callback& first = world.slots[operation.first];
    ModelSlot& first_model = world.model[operation.first];
    switch (operation.kind) {
    case OperationKind::make: {
        const long long step = next_step;
        next_step = next_step + 1;
        stxlib::OperationResult<Callback> made = make_target(operation.target, step);
        CHECK(made.succeeded());
        if (made.failed()) return;
        first = static_cast<stxlib::OperationResult<Callback>&&>(made).take_value();
        first_model = ModelSlot{operation.target, 0, step};
        return;
    }
    case OperationKind::make_refused: {
        const long long live_before = ledger.live;
        stxlib::detail::arm_vocabulary_refusals(0);
        stxlib::OperationResult<Callback> made = make_target(operation.target, 7);
        stxlib::detail::disarm_vocabulary_refusals();
        CHECK(made.failed() && (*made.error()).kind() == stxlib::ErrorKind::out_of_memory);
        CHECK(ledger.live == live_before);
        return;
    }
    case OperationKind::move_assign: {
        Callback& second = world.slots[operation.second];
        second = static_cast<Callback&&>(first);
        if (operation.first != operation.second) {
            world.model[operation.second] = first_model;
            first_model = ModelSlot{};
        }
        return;
    }
    case OperationKind::move_construct: {
        Callback moved(static_cast<Callback&&>(first));
        CHECK(first.empty());
        const ModelSlot moved_model = first_model;
        first_model = ModelSlot{};
        world.slots[operation.second] = static_cast<Callback&&>(moved);
        world.model[operation.second] = moved_model;
        CHECK(moved.empty());
        return;
    }
    case OperationKind::reset:
        first.reset();
        first_model = ModelSlot{};
        return;
    case OperationKind::call: {
        if (first.empty()) return;
        const long long argument = 10;
        const long long result = first(argument);
        first_model.total = first_model.total + first_model.step + argument;
        CHECK(result == first_model.total);
        return;
    }
    }
    CHECK(false);
}

void compare(const World& world, const u64 granted_before, const u64 released_before, const long long live_before) {
    usize heap_blocks = 0;
    long long tracked = 0;
    for (usize index = 0; index < slot_count; ++index) {
        const ModelSlot& model = world.model[index];
        const bool present = model.kind != TargetKind::none;
        CHECK(world.slots[index].present() == present);
        CHECK(static_cast<bool>(world.slots[index]) == present);
        if (on_heap(model.kind)) heap_blocks = heap_blocks + 1;
        if (model.kind == TargetKind::tracked) tracked = tracked + 1;
    }
    const u64 granted = stxlib::detail::vocabulary_allocations_granted() - granted_before;
    const u64 released = stxlib::detail::vocabulary_blocks_released() - released_before;
    CHECK(granted - released == heap_blocks);
    CHECK(ledger.live - live_before == tracked);
}

// Calls every present slot once and checks each total against the model:
// after the sequence every target must still hold its own state.
void call_all(World& world) {
    for (usize index = 0; index < slot_count; ++index) {
        Operation call{};
        call.kind = OperationKind::call;
        call.first = index;
        apply(world, call);
    }
}

usize candidates(Operation* const out) {
    usize count = 0;
    const TargetKind kinds[]{TargetKind::small, TargetKind::full, TargetKind::over, TargetKind::tracked};
    for (usize first = 0; first < slot_count; ++first) {
        for (const TargetKind kind : kinds) {
            out[count] = Operation{OperationKind::make, first, 0, kind};
            count = count + 1;
            if (on_heap(kind)) {
                out[count] = Operation{OperationKind::make_refused, first, 0, kind};
                count = count + 1;
            }
        }
        for (usize second = 0; second < slot_count; ++second) {
            out[count] = Operation{OperationKind::move_assign, first, second, TargetKind::none};
            count = count + 1;
            out[count] = Operation{OperationKind::move_construct, first, second, TargetKind::none};
            count = count + 1;
        }
        out[count] = Operation{OperationKind::reset, first, 0, TargetKind::none};
        count = count + 1;
        out[count] = Operation{OperationKind::call, first, 0, TargetKind::none};
        count = count + 1;
    }
    return count;
}

void unique_callback_model(const usize depth) {
    Operation operations[64];
    const usize operation_count = candidates(operations);
    usize sequence_index[8]{};
    CHECK(depth <= 8);
    const long long live_before = ledger.live;
    long long sequences = 0;
    for (usize length = 1; length <= depth && length <= 8; ++length) {
        for (usize position = 0; position < length; ++position) sequence_index[position] = 0;
        bool more = true;
        while (more) {
            const u64 granted_before = stxlib::detail::vocabulary_allocations_granted();
            const u64 released_before = stxlib::detail::vocabulary_blocks_released();
            {
                World world{};
                for (usize position = 0; position < length; ++position) {
                    apply(world, operations[sequence_index[position]]);
                    compare(world, granted_before, released_before, live_before);
                }
                call_all(world);
                compare(world, granted_before, released_before, live_before);
            }
            const u64 granted = stxlib::detail::vocabulary_allocations_granted() - granted_before;
            const u64 released = stxlib::detail::vocabulary_blocks_released() - released_before;
            CHECK(granted == released);
            CHECK(ledger.live == live_before);
            sequences = sequences + 1;
            usize position = length;
            more = false;
            while (position > 0) {
                position = position - 1;
                sequence_index[position] = sequence_index[position] + 1;
                if (sequence_index[position] < operation_count) {
                    more = true;
                    break;
                }
                sequence_index[position] = 0;
            }
        }
    }
    CHECK(sequences > 0);
    CHECK(ledger.errors == 0);
}

// ---- the inline/heap boundary -----------------------------------------------

struct alignas(16) OverAligned final {
    long long value;

    long long operator()(const long long argument) noexcept { return value + argument; }
};

struct FullConstant final {
    long long words[4];

    long long operator()(const long long argument) const noexcept { return words[3] + argument; }
};

struct OverConstant final {
    long long words[5];

    long long operator()(const long long argument) const noexcept { return words[4] + argument; }
};

void unique_callback_boundary() {
    static_assert(!Callback::stores_inline<OverAligned>);
    static_assert(Callback::stores_inline<FullConstant>);
    static_assert(!Callback::stores_inline<OverConstant>);
    static_assert(sizeof(Callback) == stxlib::unique_callback_buffer_size + 2 * sizeof(void (*)()));

    const u64 granted_before = stxlib::detail::vocabulary_allocations_granted();
    const u64 released_before = stxlib::detail::vocabulary_blocks_released();
    {
        stxlib::OperationResult<Callback> full = Callback::make(FullConstant{{1, 2, 3, 4}});
        CHECK(full.succeeded());
        CHECK(stxlib::detail::vocabulary_allocations_granted() == granted_before);
        Callback inline_full = static_cast<stxlib::OperationResult<Callback>&&>(full).take_value();
        CHECK(inline_full(1) == 5);

        Callback made_inline = Callback::make_inline(FullConstant{{0, 0, 0, 9}});
        CHECK(made_inline(1) == 10);
        CHECK(stxlib::detail::vocabulary_allocations_granted() == granted_before);

        stxlib::OperationResult<Callback> over = Callback::make(OverConstant{{1, 2, 3, 4, 5}});
        CHECK(over.succeeded());
        CHECK(stxlib::detail::vocabulary_allocations_granted() == granted_before + 1);
        Callback heap_over = static_cast<stxlib::OperationResult<Callback>&&>(over).take_value();
        CHECK(heap_over(1) == 6);

        stxlib::OperationResult<Callback> aligned = Callback::make(OverAligned{20});
        CHECK(aligned.succeeded());
        CHECK(stxlib::detail::vocabulary_allocations_granted() == granted_before + 2);
        Callback heap_aligned = static_cast<stxlib::OperationResult<Callback>&&>(aligned).take_value();
        CHECK(heap_aligned(1) == 21);

        // An inline make never allocates, so a refusal cannot reach it.
        stxlib::detail::arm_vocabulary_refusals(0);
        stxlib::OperationResult<Callback> unrefused = Callback::make(FullConstant{{0, 0, 0, 1}});
        stxlib::OperationResult<Callback> refused = Callback::make(OverConstant{{0, 0, 0, 0, 1}});
        stxlib::detail::disarm_vocabulary_refusals();
        CHECK(unrefused.succeeded());
        CHECK(refused.failed() && (*refused.error()).kind() == stxlib::ErrorKind::out_of_memory);
    }
    CHECK(stxlib::detail::vocabulary_blocks_released() - released_before == 2);
}

// ---- signatures: const, noexcept, results -----------------------------------

struct MutableOnly final {
    int calls;

    int operator()(const int argument) noexcept {
        calls = calls + 1;
        return argument + calls;
    }
};

struct ConstCallable final {
    int base;

    int operator()(const int argument) const noexcept { return base + argument; }
};

struct MayThrow final {
    int operator()(const int argument) const { return argument; }
};

struct ReturnsPointer final {
    int* operator()(const int) const noexcept { return nullptr; }
};

struct ThrowingMove final {
    ThrowingMove() noexcept = default;
    ThrowingMove(ThrowingMove&&) {}
    int operator()(const int argument) const noexcept { return argument; }
};

using Mutable = stxlib::UniqueCallback<int(int)>;
using Constant = stxlib::UniqueCallback<int(int) const>;
using NoThrow = stxlib::UniqueCallback<int(int) noexcept>;
using ConstantNoThrow = stxlib::UniqueCallback<int(int) const noexcept>;

template <typename CallbackType, typename Target>
concept MakeAccepts = requires(Target&& target) { CallbackType::make(static_cast<Target&&>(target)); };

template <typename CallbackType>
concept CallableAsConst = requires(const CallbackType& callback) { callback(1); };

template <typename CallbackType>
concept CallableAsMutable = requires(CallbackType& callback) { callback(1); };

// A const signature takes only a target callable as const (N4348's hole).
static_assert(Mutable::accepts<MutableOnly>);
static_assert(!Constant::accepts<MutableOnly>);
static_assert(MakeAccepts<Mutable, MutableOnly>);
static_assert(!MakeAccepts<Constant, MutableOnly>);
static_assert(Constant::accepts<ConstCallable>);
static_assert(Mutable::accepts<ConstCallable>);
// noexcept in the signature takes only a noexcept call, and is carried by
// the call operator.
static_assert(!NoThrow::accepts<MayThrow>);
static_assert(!ConstantNoThrow::accepts<MayThrow>);
static_assert(Constant::accepts<MayThrow>);
static_assert(ConstantNoThrow::accepts<ConstCallable>);
static_assert(noexcept(stxlib::detail::unique_callback_declared<NoThrow&>()(1)));
static_assert(noexcept(stxlib::detail::unique_callback_declared<const ConstantNoThrow&>()(1)));
static_assert(!noexcept(stxlib::detail::unique_callback_declared<Mutable&>()(1)));
// The call operator is const exactly for a const signature.
static_assert(CallableAsConst<Constant> && CallableAsConst<ConstantNoThrow>);
static_assert(!CallableAsConst<Mutable> && !CallableAsConst<NoThrow>);
static_assert(CallableAsMutable<Mutable>);
// Results must convert; a target must move and destroy without throwing.
static_assert(!Mutable::accepts<ReturnsPointer>);
static_assert(stxlib::UniqueCallback<void(int)>::accepts<ReturnsPointer>);
static_assert(!Mutable::accepts<ThrowingMove>);
// The argument is moved in: a named functor is refused (cast it), and so is
// a const one.
static_assert(!MakeAccepts<Mutable, MutableOnly&>);
static_assert(!MakeAccepts<Mutable, const MutableOnly>);
// Move-only.
static_assert(!__is_constructible(Mutable, const Mutable&));
static_assert(!__is_assignable(Mutable&, const Mutable&));
static_assert(__is_nothrow_constructible(Mutable, Mutable&&));

void unique_callback_signatures() {
    Mutable counting = Mutable::make_inline(MutableOnly{0});
    CHECK(counting(10) == 11);
    CHECK(counting(10) == 12);

    const Constant constant = Constant::make_inline(ConstCallable{5});
    CHECK(constant(1) == 6);
    const ConstantNoThrow quiet = ConstantNoThrow::make_inline(ConstCallable{7});
    CHECK(quiet(1) == 8);

    stxlib::UniqueCallback<void(int)> discards = stxlib::UniqueCallback<void(int)>::make_inline(ReturnsPointer{});
    discards(3);
    CHECK(discards.present());

    // Default constructed and moved-from callbacks are empty.
    Mutable empty;
    CHECK(empty.empty() && !empty);
    Mutable taken(static_cast<Mutable&&>(counting));
    CHECK(counting.empty());
    CHECK(taken(10) == 13);
    taken = static_cast<Mutable&&>(empty);
    CHECK(taken.empty());
    taken.reset();
    CHECK(taken.empty());
}

// ---- bind and from_target ---------------------------------------------------

struct Account final {
    long long balance;
};

long long deposit(Account& account, const long long amount) noexcept {
    account.balance = account.balance + amount;
    return account.balance;
}

long long peek(const Account& account, const long long amount) noexcept { return account.balance + amount; }

struct BigContext final {
    long long words[6];
};

long long sum_words(BigContext& context, const long long amount) {
    long long total = amount;
    for (const long long word : context.words) total = total + word;
    return total;
}

long long through_target(void* const context, const long long amount) {
    Account* const account = static_cast<Account*>(context);
    (*account).balance = (*account).balance + amount;
    return (*account).balance;
}

void unique_callback_bind_and_target() {
    const u64 granted_before = stxlib::detail::vocabulary_allocations_granted();
    stxlib::OperationResult<Callback> bound = Callback::bind(&deposit, Account{100});
    CHECK(bound.succeeded());
    CHECK(stxlib::detail::vocabulary_allocations_granted() == granted_before);
    Callback owned = static_cast<stxlib::OperationResult<Callback>&&>(bound).take_value();
    CHECK(owned(5) == 105);
    CHECK(owned(5) == 110);

    // A const signature's function sees the context as const.
    using Peek = stxlib::UniqueCallback<long long(long long) const noexcept>;
    stxlib::OperationResult<Peek> peeking = Peek::bind(&peek, Account{40});
    CHECK(peeking.succeeded());
    const Peek peeker = static_cast<stxlib::OperationResult<Peek>&&>(peeking).take_value();
    CHECK(peeker(2) == 42);

    // A large context goes to the heap; a refusal reports it.
    stxlib::OperationResult<Callback> big = Callback::bind(&sum_words, BigContext{{1, 2, 3, 4, 5, 6}});
    CHECK(big.succeeded());
    CHECK(stxlib::detail::vocabulary_allocations_granted() == granted_before + 1);
    Callback summing = static_cast<stxlib::OperationResult<Callback>&&>(big).take_value();
    CHECK(summing(0) == 21);
    stxlib::detail::arm_vocabulary_refusals(0);
    stxlib::OperationResult<Callback> refused = Callback::bind(&sum_words, BigContext{{0, 0, 0, 0, 0, 0}});
    stxlib::detail::disarm_vocabulary_refusals();
    CHECK(refused.failed());

    // A CallbackTarget stays borrowed: the account is the caller's.
    Account shared_account{1};
    const stxlib::CallbackTarget<long long(long long)> target =
        stxlib::CallbackTarget<long long(long long)>::bind(&through_target, &shared_account);
    Callback borrowed = Callback::from_target(target);
    CHECK(borrowed(2) == 3);
    CHECK(shared_account.balance == 3);
    const Callback unbound = Callback::from_target(stxlib::CallbackTarget<long long(long long)>{});
    CHECK(unbound.empty());
}

// ---- assignment from inside the target --------------------------------------
//
// A target that owns the next callback of a chain: `head = move(next)`,
// where next lives inside head's own target, must keep the tail and destroy
// only the old head (as Unique's list pop; security audit 2026-11-15,
// A-stxlib-include-01-F1).

using Link = stxlib::UniqueCallback<void*()>;

struct ChainLink final {
    Link next;
    TrackedAdder tracked;

    void* operator()() noexcept { return &next; }
};

[[nodiscard]] Link chain_link(Link&& next, const long long value) {
    stxlib::OperationResult<Link> made = Link::make(ChainLink{static_cast<Link&&>(next), TrackedAdder(value, 0)});
    CHECK(made.succeeded());
    Link result = static_cast<stxlib::OperationResult<Link>&&>(made).take_value();
    return result;
}

void unique_callback_inside_target() {
    const long long live_before = ledger.live;
    const u64 released_before = stxlib::detail::vocabulary_blocks_released();
    {
        Link head = chain_link(chain_link(chain_link(Link{}, 3), 2), 1);
        CHECK(ledger.live == live_before + 3);
        Link* next = static_cast<Link*>(head());
        head = static_cast<Link&&>(*next);
        CHECK(ledger.live == live_before + 2);
        CHECK(head.present());
        next = static_cast<Link*>(head());
        head = static_cast<Link&&>(*next);
        CHECK(ledger.live == live_before + 1);
        next = static_cast<Link*>(head());
        CHECK((*next).empty());
        head = static_cast<Link&&>(*next);
        CHECK(head.empty());
        CHECK(ledger.live == live_before);
    }
    CHECK(stxlib::detail::vocabulary_blocks_released() - released_before == 3);
    CHECK(ledger.errors == 0);
}

// ---- a Vector of callbacks --------------------------------------------------

// Every UniqueCallback declares TrivialRelocation, so a Vector of them grows
// by memcpy: no target's move constructor runs during growth, and each
// target, inline with a destructor (DeclaredAdder) or on the heap
// (TrackedAdder), is destroyed exactly once.
void push_made(stxlib::Vector<Callback>& callbacks, stxlib::OperationResult<Callback>&& made) {
    CHECK(made.succeeded());
    if (made.failed()) return;
    const stxlib::OperationStatus pushed =
        callbacks.push(static_cast<stxlib::OperationResult<Callback>&&>(made).take_value());
    CHECK(pushed.succeeded());
}

void unique_callback_vector_relocates() {
    const long long live_before = ledger.live;
    const long long constructed_before = ledger.constructed;
    const long long destroyed_before = ledger.destroyed;
    const u64 granted_before = stxlib::detail::vocabulary_allocations_granted();
    const u64 released_before = stxlib::detail::vocabulary_blocks_released();
    {
        stxlib::Vector<Callback> callbacks;
        const long long count = 200;
        for (long long index = 0; index < count; ++index) {
            if (index % 2 == 0) {
                DeclaredAdder declared(0, index);
                push_made(callbacks, Callback::make(static_cast<DeclaredAdder&&>(declared)));
            } else {
                push_made(callbacks, make_target(TargetKind::tracked, index));
            }
        }
        // Two constructions per target (the argument, then its place in the
        // callback): growth added none.
        CHECK(ledger.constructed - constructed_before == 2 * count);
        CHECK(ledger.live - live_before == count);
        for (long long index = 0; index < count; ++index) {
            CHECK(callbacks[static_cast<usize>(index)](0) == index);
        }
        callbacks.erase(0);
        CHECK(callbacks[0](0) == 2);
        CHECK(ledger.constructed - constructed_before == 2 * count);
    }
    CHECK(ledger.constructed - ledger.destroyed == constructed_before - destroyed_before);
    CHECK(stxlib::detail::vocabulary_blocks_released() - released_before ==
          stxlib::detail::vocabulary_allocations_granted() - granted_before);
    CHECK(ledger.errors == 0);
}

void unique_callback_vector() {
    const long long constructed_before = ledger.constructed;
    const long long destroyed_before = ledger.destroyed;
    const u64 granted_before = stxlib::detail::vocabulary_allocations_granted();
    const u64 released_before = stxlib::detail::vocabulary_blocks_released();
    {
        stxlib::Vector<Callback> callbacks;
        const long long count = 200;
        for (long long index = 0; index < count; ++index) {
            stxlib::OperationResult<Callback> made = index % 2 == 0 ? make_target(TargetKind::tracked, index)
                                                                    : make_target(TargetKind::small, index);
            CHECK(made.succeeded());
            const stxlib::OperationStatus pushed =
                callbacks.push(static_cast<stxlib::OperationResult<Callback>&&>(made).take_value());
            CHECK(pushed.succeeded());
        }
        CHECK(callbacks.count() == static_cast<usize>(count));
        for (long long index = 0; index < count; ++index) {
            CHECK(callbacks[static_cast<usize>(index)](0) == index);
        }
        // Each tracked target was built once in make_target's argument and
        // once in its block; growth moved no target.
        CHECK(ledger.constructed - constructed_before == count);
        CHECK(ledger.live >= count / 2);
        callbacks.erase(0);
        CHECK(callbacks[0](0) == 2);
    }
    CHECK(ledger.constructed - ledger.destroyed == constructed_before - destroyed_before);
    CHECK(stxlib::detail::vocabulary_blocks_released() - released_before ==
          stxlib::detail::vocabulary_allocations_granted() - granted_before);
    CHECK(ledger.errors == 0);
}

} // namespace

int main(const int argc, char** const argv) {
    usize depth = 3;
    if (argc == 3 && std::strcmp(argv[1], "--depth") == 0) depth = static_cast<usize>(std::strtoul(argv[2], nullptr, 10));
    unique_callback_model(depth);
    unique_callback_boundary();
    unique_callback_signatures();
    unique_callback_bind_and_target();
    unique_callback_inside_target();
    unique_callback_vector();
    unique_callback_vector_relocates();
    CHECK(ledger.live == 0);
    CHECK(ledger.errors == 0);
    return stxlib_tests::finish("unique_callback");
}
