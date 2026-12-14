// Tests of the cast helpers (include/stxlib/casts.hpp, STXC B1): each
// helper's admitted uses compile and give the conversion's result, and each
// wrong use does not compile (checked through concepts over the helpers'
// constraints, so a refused use is a false static_assert here, not a broken
// build).

#include "stxlib/casts.hpp"
#include "stxlib/detail/construct.hpp"

#include "test_support.hpp"

namespace {

using stxlib::Byte;
using stxlib::ErasedFunction;
using stxlib::StorageFor;
using stxlib::uptr;
using stxlib::usize;

// ---- what compiles and what does not ---------------------------------------

template <typename To, typename From>
concept byte_viewable = requires(From* object) { stxlib::byte_view<To>(object); };

template <typename Object>
concept addressable = requires(Object* object) { stxlib::address_value(object); };

template <typename Object, usize Alignment, typename From>
concept placed = requires(From* bytes) { stxlib::storage_as<Object, Alignment>(bytes); };

template <typename Owner, typename Member>
concept owned_by = requires(Member& member) { stxlib::first_member_of<Owner>(member); };

template <typename Function>
concept erasable = requires(Function* function) { stxlib::erase_function(function); };

struct Pair final {
    int first;
    int second;
};

// The byte types, with const and volatile kept.
static_assert(byte_viewable<char, int>);
static_assert(byte_viewable<unsigned char, Pair>);
static_assert(byte_viewable<const char, const int>);
static_assert(byte_viewable<const unsigned char, int>);
static_assert(byte_viewable<const volatile char, volatile int>);
static_assert(byte_viewable<char, void>);
// Not a byte type: char8_t, char16_t, signed char, int.
static_assert(!byte_viewable<char8_t, char>);
static_assert(!byte_viewable<char16_t, unsigned short>);
static_assert(!byte_viewable<signed char, int>);
static_assert(!byte_viewable<int, char>);
// const or volatile dropped.
static_assert(!byte_viewable<char, const int>);
static_assert(!byte_viewable<char, volatile int>);

static_assert(addressable<int>);
static_assert(addressable<const void>);

// The declared alignment covers the object's.
static_assert(placed<unsigned long long, alignof(unsigned long long), Byte>);
static_assert(placed<unsigned long long, 4096, Byte>);
static_assert(placed<const Pair, 16, const Byte>);
static_assert(!placed<unsigned long long, 1, Byte>);
static_assert(!placed<Pair, 2, Byte>);
// Storage may also be addressed as a scoped enumeration over unsigned char
// (std::byte), never as a plain enumeration.
enum class Octet : unsigned char {};
enum PlainOctet : unsigned char {};
static_assert(placed<unsigned long long, 8, Octet>);
static_assert(!placed<unsigned long long, 8, PlainOctet>);
static_assert(!byte_viewable<Octet, int>);
// const kept; bytes only.
static_assert(!placed<Pair, 16, const Byte>);
static_assert(!placed<Pair, 16, unsigned short>);

struct OnlyMember final {
    Pair value;
};
struct TwoMembers final {
    Pair value;
    int more;
};
struct NotStandardLayout final {
    Pair value;

private:
    int hidden_{};
};
struct Empty final {};
struct EmptyOwner final {
    Empty empty;
};

static_assert(owned_by<OnlyMember, Pair>);
static_assert(owned_by<EmptyOwner, Empty>);
static_assert(!owned_by<TwoMembers, Pair>);
static_assert(!owned_by<NotStandardLayout, Pair>);

int add_one(const int value) { return value + 1; }
double halve(const double value) { return value / 2.0; }

static_assert(erasable<int(int)>);
static_assert(!erasable<int>);

// ---- what the conversions give --------------------------------------------

void byte_views() {
    const unsigned int value = 0x01020304U;
    const unsigned char* const bytes = stxlib::byte_view<const unsigned char>(&value);
    unsigned int sum = 0U;
    for (usize index = 0; index < sizeof(value); ++index) sum += bytes[index];
    CHECK(sum == 1U + 2U + 3U + 4U);
    char text[4] = {'a', 'b', 'c', '\0'};
    unsigned char* const writable = stxlib::byte_view<unsigned char>(&text[0]);
    writable[1] = static_cast<unsigned char>('z');
    CHECK(text[1] == 'z');
}

void address_values() {
    int values[2] = {1, 2};
    const uptr first = stxlib::address_value(&values[0]);
    const uptr second = stxlib::address_value(&values[1]);
    CHECK(second - first == sizeof(int));
    CHECK(stxlib::address_value(static_cast<const void*>(nullptr)) == 0U);
}

void storage_slots() {
    StorageFor<Pair, 3> storage{};
    Pair* const made = stxlib::detail::construct<Pair>(stxlib::storage_slot(storage, 1), Pair{7, 8});
    Pair* const found = stxlib::storage_object(storage, 1);
    CHECK(found == made);
    CHECK((*found).first == 7 && (*found).second == 8);
    const StorageFor<Pair, 3>& read_only = storage;
    const Pair* const seen = stxlib::storage_object(read_only, 1);
    CHECK((*seen).second == 8);
    static_assert(alignof(StorageFor<Pair, 3>) == alignof(Pair));
    static_assert(sizeof(StorageFor<Pair, 3>) == 3 * sizeof(Pair));
}

void aligned_storage() {
    alignas(16) Byte bytes[32] = {};
    Pair* const made = stxlib::detail::construct<Pair>(static_cast<void*>(&bytes[16]), Pair{3, 4});
    Pair* const found = stxlib::storage_as<Pair, 16>(&bytes[16]);
    CHECK(found == made);
    CHECK((*found).first == 3);
}

void first_members() {
    OnlyMember owner{Pair{5, 6}};
    OnlyMember& found = stxlib::first_member_of<OnlyMember>(owner.value);
    CHECK(&found == &owner);
    const OnlyMember& read_only = owner;
    const OnlyMember& seen = stxlib::first_member_of<OnlyMember>(read_only.value);
    CHECK(&seen == &owner);
}

void function_handles() {
    const ErasedFunction erased = stxlib::erase_function(&add_one);
    int (*const restored)(int) = stxlib::restore_function<int(int)>(erased);
    CHECK(restored == &add_one);
    CHECK(restored(41) == 42);
    const ErasedFunction other = stxlib::erase_function(&halve);
    CHECK(stxlib::restore_function<double(double)>(other)(3.0) == 1.5);
    CHECK(stxlib::function_identity(&add_one) != stxlib::function_identity(&halve));
    CHECK(stxlib::function_identity(&add_one) == stxlib::function_identity(&add_one));
}

} // namespace

int main() {
    byte_views();
    address_values();
    storage_slots();
    aligned_storage();
    first_members();
    function_handles();
    return stxlib_tests::finish("casts");
}
