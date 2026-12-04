// Tests of trivial relocation (include/stxlib/trivial_relocation.hpp) and of
// Vector's byte-copy paths for elements that declare it (std:: weak spots
// audit 2026-12-01, item 2).
//
// What is exhaustive here, and over which domain:
// - for each element kind below, every sequence of up to `depth`
//   operations (default 4) from the empty vector, over push, insert at
//   every index, erase at every index, erase_range of every first and
//   length, take_last, truncate to every smaller count, reserve, and push
//   and insert with the allocation refused. After every prefix the
//   vector's values are compared with a std::vector<int> model, and once
//   the vector is gone every object the replay made has been destroyed
//   exactly once (a counting element type: no leak, no double destruction);
// - element kinds: Unique<Counted>, Shared<Counted>, Optional<Unique<Counted>>
//   and Ticket (a declared element that counts its move constructions),
//   plus PlainTicket (the same type undeclared) as the element-wise
//   reference.
// The move-construction counts prove which path ran: growth, erase and the
// shift of insert move a declared element's bytes and call no move
// constructor; an undeclared one is moved one by one.

#include "stxlib/boundary.hpp"
#include "stxlib/detail/vocabulary_allocation.hpp"
#include "stxlib/optional.hpp"
#include "stxlib/shared.hpp"
#include "stxlib/trivial_relocation.hpp"
#include "stxlib/unique.hpp"
#include "stxlib/vector.hpp"

#include "test_support.hpp"

#include <cstdlib>
#include <cstring>
#include <vector>

namespace {

using stxlib::usize;

// ---- the ledger: every object made gets an id, destroyed exactly once ------

struct Ledger final {
    std::vector<int> destructions{};
    long long move_constructions{0};
    long long errors{0};
};

Ledger ledger{};

int next_id() {
    ledger.destructions.push_back(0);
    const int result = static_cast<int>(ledger.destructions.size()) - 1;
    return result;
}

void destroyed(const int id) {
    if (id < 0) return;
    if (static_cast<usize>(id) >= ledger.destructions.size()) {
        ledger.errors = ledger.errors + 1;
        return;
    }
    ledger.destructions[static_cast<usize>(id)] = ledger.destructions[static_cast<usize>(id)] + 1;
}

// Every object made since `first` was destroyed exactly once.
bool all_destroyed_once(const usize first) {
    for (usize index = first; index < ledger.destructions.size(); ++index) {
        if (ledger.destructions[index] != 1) return false;
    }
    return true;
}

// The object an owner holds: counted, never moved (it lives in its block).
struct Counted final {
    int value;
    int id;

    explicit Counted(const int initial) noexcept : value(initial), id(next_id()) {}
    Counted(const Counted&) = delete;
    Counted& operator=(const Counted&) = delete;
    ~Counted() { destroyed(id); }
};

// A value element that counts its move constructions. A moved-from ticket
// holds id -1 and its destructor counts nothing, so "destroyed exactly
// once" holds for both paths: element-wise (the source is moved from, then
// destroyed) and by bytes (the source is abandoned, never destroyed).
template <bool Declared>
struct TicketOf final {
    int value;
    int id;

    explicit TicketOf(const int initial) noexcept : value(initial), id(next_id()) {}
    TicketOf(const TicketOf&) = delete;
    TicketOf(TicketOf&& other) noexcept : value(other.value), id(other.id) {
        other.id = -1;
        ledger.move_constructions = ledger.move_constructions + 1;
    }
    TicketOf& operator=(const TicketOf&) = delete;
    TicketOf& operator=(TicketOf&&) = delete;
    ~TicketOf() { destroyed(id); }
};

using Ticket = TicketOf<true>;
using PlainTicket = TicketOf<false>;

} // namespace

template <>
struct stxlib::TrivialRelocation<Ticket> {
    static constexpr bool declared = true;
};

namespace {

// ---- the declarations -------------------------------------------------------

static_assert(stxlib::relocates_trivially<stxlib::Unique<Counted>>, "Unique declares trivial relocation");
static_assert(stxlib::relocates_trivially<stxlib::Shared<Counted>>, "Shared declares trivial relocation");
static_assert(stxlib::relocates_trivially<stxlib::Weak<Counted>>, "Weak declares trivial relocation");
static_assert(stxlib::relocates_trivially<stxlib::Optional<stxlib::Unique<Counted>>>,
              "Optional of an owner declares trivial relocation");
static_assert(stxlib::relocates_trivially<Ticket>, "an explicit declaration is honoured");
static_assert(!stxlib::relocates_trivially<PlainTicket>, "nothing is detected: no declaration, no relocation");
static_assert(!stxlib::relocates_trivially<stxlib::Optional<PlainTicket>>,
              "Optional declares only what its Value declares");
static_assert(stxlib::relocates_trivially<int>, "a trivially copyable type always relocates by bytes");
static_assert(!stxlib::TrivialRelocation<int>::declared, "the primary template declares nothing");
static_assert(!stxlib::TrivialRelocation<PlainTicket>::declared, "the primary template declares nothing");
static_assert(sizeof(stxlib::Unique<Counted>) == 3 * sizeof(void*), "Unique's layout is unchanged");
static_assert(sizeof(stxlib::Shared<Counted>) == 2 * sizeof(void*), "Shared's layout is unchanged");

// trivial_abi took effect (STXlib is clang-only). __is_trivially_relocatable counts a
// class that is trivial for the purpose of calls, so it is true for an owner
// with a user-written move and destructor only under the attribute.
// __builtin_is_cpp_trivially_relocatable (P2786) does not count the
// attribute (checked on the M4, LLVM 22.1.8), so it cannot prove it. LLVM 22
// deprecates __is_trivially_relocatable (-Wdeprecated-builtins, an error
// under -Werror); the warning is silenced around these checks only, here in
// a test, not in the public headers. The two owners below keep the checks
// from passing vacuously: the same body is false without the attribute and
// true with it.
//
// Not on the Microsoft C++ ABI (the msvc target, _MSC_VER defined): there
// the attribute does not make these classes trivial for calls (Windows
// run, 2026-12-03: these asserts failed), so the builtin cannot show it.
// The library's own declaration (relocates_trivially, checked above) is
// what Vector relies on, and holds on every target.
#if defined(__clang__) && defined(__has_builtin) && !defined(_MSC_VER)
#if __has_builtin(__is_trivially_relocatable)
struct OwnerWithoutTrivialAbi final {
    int handle{0};
    OwnerWithoutTrivialAbi() noexcept = default;
    OwnerWithoutTrivialAbi(OwnerWithoutTrivialAbi&& other) noexcept : handle(other.handle) { other.handle = 0; }
    ~OwnerWithoutTrivialAbi() { handle = 0; }
};
struct [[clang::trivial_abi]] OwnerWithTrivialAbi final {
    int handle{0};
    OwnerWithTrivialAbi() noexcept = default;
    OwnerWithTrivialAbi(OwnerWithTrivialAbi&& other) noexcept : handle(other.handle) { other.handle = 0; }
    ~OwnerWithTrivialAbi() { handle = 0; }
};
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-builtins"
static_assert(!__is_trivially_relocatable(OwnerWithoutTrivialAbi), "a user move and destructor alone: not relocatable");
static_assert(__is_trivially_relocatable(OwnerWithTrivialAbi), "the same owner under trivial_abi: relocatable");
static_assert(__is_trivially_relocatable(stxlib::Unique<Counted>), "Unique must be [[clang::trivial_abi]]");
static_assert(__is_trivially_relocatable(stxlib::Shared<Counted>), "Shared must be [[clang::trivial_abi]]");
static_assert(__is_trivially_relocatable(stxlib::Weak<Counted>), "Weak must be [[clang::trivial_abi]]");
#pragma clang diagnostic pop
#endif
#endif

// ---- element kinds: how to make one and read its value ---------------------

struct UniqueKind final {
    using Element = stxlib::Unique<Counted>;
    static Element make(const int value) {
        stxlib::OperationResult<Element> made = Element::make(value);
        CHECK(made.succeeded());
        Element result = static_cast<stxlib::OperationResult<Element>&&>(made).take_value();
        return result;
    }
    static int read(const Element& element) { return element.present() ? (*element).value : -1; }
};

struct SharedKind final {
    using Element = stxlib::Shared<Counted>;
    static Element make(const int value) {
        stxlib::OperationResult<Element> made = Element::make(value);
        CHECK(made.succeeded());
        Element result = static_cast<stxlib::OperationResult<Element>&&>(made).take_value();
        return result;
    }
    static int read(const Element& element) {
        // One owner each: relocation never adds or drops a count.
        if (element.owner_count() != 1) ledger.errors = ledger.errors + 1;
        return element.present() ? (*element).value : -1;
    }
};

struct OptionalKind final {
    using Element = stxlib::Optional<stxlib::Unique<Counted>>;
    static Element make(const int value) {
        Element result = Element::of(UniqueKind::make(value));
        return result;
    }
    static int read(const Element& element) {
        const stxlib::Unique<Counted>* const held = element.value();
        return held == nullptr ? -2 : UniqueKind::read(*held);
    }
};

template <typename TicketType>
struct TicketKind final {
    using Element = TicketType;
    static Element make(const int value) {
        Element result(value);
        return result;
    }
    static int read(const Element& element) { return element.value; }
};

// ---- the explorer -----------------------------------------------------------

enum class Step : unsigned char {
    push,
    insert,
    erase,
    erase_range,
    take_last,
    truncate,
    reserve,
    push_refused,
    insert_refused,
};

struct Operation final {
    Step step;
    usize first;
    usize length;
};

struct Tally final {
    long long sequences{0};
    long long refusals{0};
};

Tally tally{};

// Applies one operation to the vector and to the model; false when it does
// not apply in this state (an index out of range).
template <typename Kind>
bool apply(stxlib::Vector<typename Kind::Element>& vector, std::vector<int>& model, const Operation operation,
           int& fresh) {
    using Element = typename Kind::Element;
    const usize count = model.size();
    switch (operation.step) {
    case Step::push: {
        fresh = fresh + 1;
        Element element = Kind::make(fresh);
        const stxlib::OperationStatus pushed = vector.push(static_cast<Element&&>(element));
        CHECK(pushed.succeeded());
        model.push_back(fresh);
        return true;
    }
    case Step::insert: {
        if (operation.first > count) return false;
        fresh = fresh + 1;
        Element element = Kind::make(fresh);
        const stxlib::OperationStatus inserted = vector.insert(operation.first, static_cast<Element&&>(element));
        CHECK(inserted.succeeded());
        model.insert(model.begin() + static_cast<long>(operation.first), fresh);
        return true;
    }
    case Step::erase:
        if (operation.first >= count) return false;
        vector.erase(operation.first);
        model.erase(model.begin() + static_cast<long>(operation.first));
        return true;
    case Step::erase_range:
        if (operation.first > count || operation.length > count - operation.first || operation.length < 2) {
            return false;
        }
        vector.erase_range(operation.first, operation.length);
        model.erase(model.begin() + static_cast<long>(operation.first),
                    model.begin() + static_cast<long>(operation.first + operation.length));
        return true;
    case Step::take_last: {
        if (count == 0) return false;
        Element last = vector.take_last();
        CHECK(Kind::read(last) == model.back());
        model.pop_back();
        return true;
    }
    case Step::truncate:
        if (operation.first >= count) return false;
        vector.truncate(operation.first);
        model.resize(operation.first);
        return true;
    case Step::reserve: {
        const stxlib::OperationStatus reserved = vector.reserve(vector.capacity() + 3);
        CHECK(reserved.succeeded());
        return true;
    }
    case Step::push_refused:
    case Step::insert_refused: {
        // Only a full vector allocates; refusing then changes nothing and
        // leaves the argument not moved from.
        if (vector.count() != vector.capacity()) return false;
        if (operation.step == Step::insert_refused && operation.first > count) return false;
        fresh = fresh + 1;
        Element element = Kind::make(fresh);
        stxlib::detail::arm_vocabulary_refusals(0);
        const stxlib::OperationStatus refused = operation.step == Step::push_refused
                                                    ? vector.push(static_cast<Element&&>(element))
                                                    : vector.insert(operation.first, static_cast<Element&&>(element));
        stxlib::detail::disarm_vocabulary_refusals();
        CHECK(refused.failed());
        CHECK(Kind::read(element) == fresh);
        tally.refusals = tally.refusals + 1;
        return true;
    }
    }
    return false;
}

template <typename Kind>
void compare(const stxlib::Vector<typename Kind::Element>& vector, const std::vector<int>& model) {
    CHECK(vector.count() == model.size());
    if (vector.count() != model.size()) return;
    for (usize index = 0; index < model.size(); ++index) {
        CHECK(Kind::read(vector[index]) == model[index]);
    }
}

// Replays `sequence` from the empty vector, checking after every operation;
// false when an operation does not apply (the sequence is not explored).
template <typename Kind>
bool replay(const std::vector<Operation>& sequence) {
    const usize first_id = ledger.destructions.size();
    bool applies = true;
    {
        stxlib::Vector<typename Kind::Element> vector;
        std::vector<int> model;
        int fresh = 0;
        for (const Operation& operation : sequence) {
            if (!apply<Kind>(vector, model, operation, fresh)) {
                applies = false;
                break;
            }
            compare<Kind>(vector, model);
        }
    }
    CHECK(all_destroyed_once(first_id));
    // Every object of this replay is gone; forget them so the ledger stays
    // the size of one replay.
    ledger.destructions.resize(first_id);
    return applies;
}

std::vector<Operation> candidates() {
    std::vector<Operation> result;
    const usize widest = 5;
    result.push_back(Operation{Step::push, 0, 0});
    result.push_back(Operation{Step::take_last, 0, 0});
    result.push_back(Operation{Step::reserve, 0, 0});
    result.push_back(Operation{Step::push_refused, 0, 0});
    for (usize first = 0; first <= widest; ++first) {
        result.push_back(Operation{Step::insert, first, 0});
        result.push_back(Operation{Step::insert_refused, first, 0});
        result.push_back(Operation{Step::erase, first, 0});
        result.push_back(Operation{Step::truncate, first, 0});
        for (usize length = 2; first + length <= widest; ++length) {
            result.push_back(Operation{Step::erase_range, first, length});
        }
    }
    return result;
}

template <typename Kind>
void explore(std::vector<Operation>& sequence, const std::vector<Operation>& steps, const usize depth) {
    if (sequence.size() == depth) return;
    for (const Operation& operation : steps) {
        sequence.push_back(operation);
        if (replay<Kind>(sequence)) {
            tally.sequences = tally.sequences + 1;
            explore<Kind>(sequence, steps, depth);
        }
        sequence.pop_back();
    }
}

template <typename Kind>
void exhaustive(const usize depth) {
    const long long before = tally.sequences;
    std::vector<Operation> sequence;
    explore<Kind>(sequence, candidates(), depth);
    CHECK(tally.sequences > before);
}

// ---- which path ran ---------------------------------------------------------

// Growth, erase and insert's shift move a declared element's bytes and call
// no move constructor; the undeclared twin is moved one by one.
template <typename TicketType>
long long moves_for_growth_erase_and_insert() {
    const usize first_id = ledger.destructions.size();
    long long shifted = 0;
    {
        stxlib::Vector<TicketType> vector;
        const stxlib::OperationStatus reserved = vector.reserve(8);
        CHECK(reserved.succeeded());
        for (int value = 1; value <= 8; ++value) {
            const stxlib::OperationStatus pushed = vector.emplace(value);
            CHECK(pushed.succeeded());
        }
        const long long start = ledger.move_constructions;
        // Growth: the 8 elements move to a new block.
        const stxlib::OperationStatus grown = vector.reserve(32);
        CHECK(grown.succeeded());
        // Erase at the front: 7 elements move down.
        vector.erase(0);
        // Insert at the front within the capacity: 7 elements move up, and
        // the argument moves twice (into a local, then into place).
        const stxlib::OperationStatus inserted = vector.insert(0, TicketType(100));
        CHECK(inserted.succeeded());
        shifted = ledger.move_constructions - start;
        CHECK(vector.count() == 8);
        CHECK(vector[0].value == 100);
        for (usize index = 1; index < 8; ++index) CHECK(vector[index].value == static_cast<int>(index) + 1);
    }
    CHECK(all_destroyed_once(first_id));
    return shifted;
}

void relocation_paths() {
    const long long declared = moves_for_growth_erase_and_insert<Ticket>();
    const long long plain = moves_for_growth_erase_and_insert<PlainTicket>();
    // Declared: only the argument's two moves. Plain: 8 + 7 + 7 + 2 (erase
    // and insert shift by construction, PlainTicket having no assignment).
    CHECK(declared == 2);
    CHECK(plain == 24);
}

// A Vector of owners grows past several reallocations and keeps every
// object at its address (relocation moves the owners, never the objects).
void owners_keep_their_objects() {
    const usize first_id = ledger.destructions.size();
    {
        stxlib::Vector<stxlib::Unique<Counted>> owners;
        std::vector<const Counted*> addresses;
        for (int value = 0; value < 200; ++value) {
            stxlib::Unique<Counted> owner = UniqueKind::make(value);
            addresses.push_back(owner.get());
            const stxlib::OperationStatus pushed = owners.push(static_cast<stxlib::Unique<Counted>&&>(owner));
            CHECK(pushed.succeeded());
            CHECK(owner.empty());
        }
        for (usize index = 0; index < 200; ++index) {
            CHECK(owners[index].get() == addresses[index]);
            CHECK((*owners[index]).value == static_cast<int>(index));
        }
        owners.erase_range(10, 100);
        CHECK(owners.count() == 100);
        CHECK(owners[10].get() == addresses[110]);
    }
    CHECK(all_destroyed_once(first_id));
}

// A Weak observing an object whose owner is relocated still locks it.
void weak_survives_relocation() {
    const usize first_id = ledger.destructions.size();
    {
        stxlib::Vector<stxlib::Shared<Counted>> owners;
        stxlib::Vector<stxlib::Weak<Counted>> observers;
        for (int value = 0; value < 40; ++value) {
            stxlib::Shared<Counted> owner = SharedKind::make(value);
            const stxlib::OperationStatus observed = observers.push(stxlib::Weak<Counted>(owner));
            CHECK(observed.succeeded());
            const stxlib::OperationStatus pushed = owners.push(static_cast<stxlib::Shared<Counted>&&>(owner));
            CHECK(pushed.succeeded());
        }
        owners.erase(0);
        CHECK(observers[0].expired());
        for (usize index = 1; index < 40; ++index) {
            stxlib::Shared<Counted> locked = observers[index].lock();
            CHECK(locked.present());
            CHECK(locked.present() && (*locked).value == static_cast<int>(index));
            CHECK(locked.owner_count() == 2);
        }
    }
    CHECK(all_destroyed_once(first_id));
}

} // namespace

int main(const int argc, char** const argv) {
    usize depth = 4;
    if (argc == 3 && std::strcmp(argv[1], "--depth") == 0) depth = static_cast<usize>(std::strtoul(argv[2], nullptr, 10));
    exhaustive<UniqueKind>(depth);
    exhaustive<SharedKind>(depth);
    exhaustive<OptionalKind>(depth);
    exhaustive<TicketKind<Ticket>>(depth);
    exhaustive<TicketKind<PlainTicket>>(depth);
    CHECK(tally.refusals > 0);
    relocation_paths();
    owners_keep_their_objects();
    weak_survives_relocation();
    CHECK(ledger.errors == 0);
    return stxlib_tests::finish("trivial_relocation");
}
