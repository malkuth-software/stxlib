// Whether a clause takes a thrown type, by the Itanium C++ ABI's run-time
// type information (section 2.9.5, "RTTI Layout"): the class hierarchy is
// walked, which the Microsoft ABI's compiler has already done
// (types_microsoft.cpp). The rules are [except.handle]p3 and, for pointers,
// [conv.qual], [conv.ptr] and [conv.fctptr].
//
// A type_info is read as plain memory by the layout below. Each image may
// have its own copy of a type's information and of the C++ library's
// type_info classes, so types are compared by name, and so is a type_info's
// own class, which says what follows its name.

#include "hosted/exceptions/itanium.hpp"
#include "hosted/exceptions/reading.hpp"

#if defined(STXLIB_OWN_EXCEPTIONS) && !defined(_MSC_VER)

namespace stxlib::exceptions {

namespace {

// A type_info: its vtable's address, its name, then by kind:
struct TypeInfo final {
    const void* const* table;
    const char* name;
};
struct SingleBase final { // __si_class_type_info: one public base at offset 0
    TypeInfo type;
    const TypeInfo* base;
};
struct BaseEntry final {
    const TypeInfo* base;
    i64 flags_and_offset; // bit 0: virtual, bit 1: public; above bit 8 the offset, or its place in the vtable
};
struct ManyBases final { // __vmi_class_type_info
    TypeInfo type;
    u32 flags;
    u32 count;
};
struct PointerType final { // __pointer_type_info; a pointer to member adds its class
    TypeInfo type;
    u32 qualifiers;
    const TypeInfo* pointee;
    const TypeInfo* member_of;
};

constexpr i64 base_is_virtual = 1;
constexpr i64 base_is_public = 2;
constexpr u32 qualifier_mask = 7; // const, volatile, restrict
constexpr u32 qualifier_const = 1;
constexpr u32 qualifier_noexcept = 64;

enum class Kind : u8 { other = 0, function = 1, lone_class = 2, single_base = 3, many_bases = 4, pointer = 5, member_pointer = 6 };

// Apple marks a name other images may repeat in the pointer's top bit.
const char* text_of(const char* const name) noexcept {
#if defined(__APPLE__)
    constexpr uptr repeated = static_cast<uptr>(1) << 63;
    const char* const result = reinterpret_cast<const char*>(reinterpret_cast<uptr>(name) & ~repeated);
    return result;
#else
    return name;
#endif
}

Kind kind_of(const TypeInfo& type) noexcept {
    // The word before the vtable's first function is the type_info of the
    // type_info's own class.
    const TypeInfo* const own = static_cast<const TypeInfo*>(type.table[-1]);
    if (own == nullptr) return Kind::other;
    const char* const name = text_of((*own).name);
    struct Named final {
        const char* name;
        Kind kind;
    };
    static constexpr Named kinds[] = {
        {"N10__cxxabiv120__si_class_type_infoE", Kind::single_base},
        {"N10__cxxabiv117__class_type_infoE", Kind::lone_class},
        {"N10__cxxabiv121__vmi_class_type_infoE", Kind::many_bases},
        {"N10__cxxabiv119__pointer_type_infoE", Kind::pointer},
        {"N10__cxxabiv120__function_type_infoE", Kind::function},
        {"N10__cxxabiv129__pointer_to_member_type_infoE", Kind::member_pointer},
    };
    for (const Named& known : kinds) {
        if (__builtin_strcmp(name, known.name) == 0) return known.kind;
    }
    return Kind::other;
}

bool is_class(const Kind kind) noexcept {
    return kind == Kind::lone_class || kind == Kind::single_base || kind == Kind::many_bases;
}

// One type, wherever its information lies. A name of an unnamed namespace
// names a different type in every source file, so those are one only by
// address.
bool same_type(const TypeInfo& left, const TypeInfo& right) noexcept {
    if (&left == &right) return true;
    const char* const a = text_of(left.name);
    const char* const b = text_of(right.name);
    if (a == b) return true;
    if (*a == '*' || __builtin_strcmp(a, b) != 0) return false;
    return __builtin_strstr(a, "_GLOBAL__N_1") == nullptr;
}

const PointerType& as_pointer(const TypeInfo& type) noexcept {
    const PointerType& result = reinterpret_cast<const PointerType&>(type);
    return result;
}

// --- a class's bases --------------------------------------------------------------------

// A base on the way down from the thrown class. Which subobject it is, known
// without an object (a thrown null pointer has none): the virtual base last
// passed, of which a complete object has one, and the distance from it.
struct Place final {
    const TypeInfo* type;
    const Byte* object;
    const TypeInfo* anchor;
    i64 distance;
    bool open;     // every step to it is public
    u32 next_base;
};

struct Subobject final {
    bool found{false};
    bool open{false};
    const Byte* object{nullptr};
    const TypeInfo* anchor{nullptr};
    i64 distance{0};
};

// The base `index` of the class at `place`, or false past the last.
bool base_at(const Place& place, const u32 index, Place& out) noexcept {
    const Kind kind = kind_of(*place.type);
    if (kind == Kind::single_base && index == 0) {
        out = place;
        out.type = (*reinterpret_cast<const SingleBase*>(place.type)).base;
        out.next_base = 0;
        return true;
    }
    if (kind != Kind::many_bases) return false;
    const ManyBases& many = *reinterpret_cast<const ManyBases*>(place.type);
    if (index >= many.count) return false;
    const BaseEntry& entry = reinterpret_cast<const BaseEntry*>(&many + 1)[index];
    const i64 written = entry.flags_and_offset >> 8;
    out = place;
    out.type = entry.base;
    out.next_base = 0;
    out.open = place.open && (entry.flags_and_offset & base_is_public) != 0;
    if ((entry.flags_and_offset & base_is_virtual) != 0) {
        out.anchor = entry.base;
        out.distance = 0;
        if (place.object != nullptr) {
            const uptr table = read_at<uptr>(place.object);
            out.object = place.object + read_at<i64>(moved(table, written));
        }
    } else {
        out.distance = place.distance + written;
        if (place.object != nullptr) out.object = place.object + written;
    }
    return true;
}

bool same_anchor(const TypeInfo* const left, const TypeInfo* const right) noexcept {
    if (left == nullptr || right == nullptr) return left == right;
    return same_type(*left, *right);
}

// Whether `wanted` is an unambiguous public base of `thrown`; if so, where
// it is in `object`.
bool find_base(const TypeInfo& wanted, const TypeInfo& thrown, const Byte* const object, void*& received) noexcept {
    constexpr u32 deepest = 64;
    Place way[deepest];
    way[0] = Place{&thrown, object, nullptr, 0, true, 0};
    u32 depth = 1;
    Subobject result{};
    while (depth != 0) {
        Place& place = way[depth - 1];
        if (place.next_base == 0 && same_type(*place.type, wanted)) {
            if (!result.found) {
                result = Subobject{true, place.open, place.object, place.anchor, place.distance};
            } else if (same_anchor(result.anchor, place.anchor) && result.distance == place.distance) {
                result.open = result.open || place.open; // a virtual base reached a second way
            } else {
                return false;
            }
            depth -= 1;
            continue;
        }
        if (depth == deepest) stop("a thrown class has more than 64 levels of bases", nullptr);
        if (!base_at(place, place.next_base, way[depth])) {
            depth -= 1;
            continue;
        }
        place.next_base += 1;
        depth += 1;
    }
    if (!result.found || !result.open) return false;
    received = const_cast<Byte*>(result.object);
    return true;
}

// --- pointers ------------------------------------------------------------------------------

bool qualifies(const PointerType& wanted, const PointerType& thrown) noexcept {
    if ((thrown.qualifiers & qualifier_mask & ~wanted.qualifiers) != 0) return false;
    // A handler for a pointer to a noexcept function takes no other.
    return (wanted.qualifiers & qualifier_noexcept) == 0 || (thrown.qualifiers & qualifier_noexcept) != 0;
}

bool same_member_class(const PointerType& wanted, const PointerType& thrown, const Kind kind) noexcept {
    return kind != Kind::member_pointer || same_type(*wanted.member_of, *thrown.member_of);
}

// A pointer to pointers takes one with fewer qualifiers inside only when it
// is const at every level above ([conv.qual]p3).
bool qualifies_inside(const PointerType& wanted, const PointerType& thrown) noexcept {
    const PointerType* outer = &wanted;
    const TypeInfo* to = wanted.pointee;
    const TypeInfo* from = thrown.pointee;
    while (true) {
        const Kind kind = kind_of(*to);
        if (kind != kind_of(*from) || (kind != Kind::pointer && kind != Kind::member_pointer)) return false;
        const PointerType& inner_to = as_pointer(*to);
        const PointerType& inner_from = as_pointer(*from);
        if (((*outer).qualifiers & qualifier_const) == 0) return false;
        if (!qualifies(inner_to, inner_from) || !same_member_class(inner_to, inner_from, kind)) return false;
        if (same_type(*inner_to.pointee, *inner_from.pointee)) return true;
        outer = &inner_to;
        to = inner_to.pointee;
        from = inner_from.pointee;
    }
}

bool pointer_takes(const TypeInfo& wanted_type, const TypeInfo& thrown_type, void* const object, void*& received) noexcept {
    const PointerType& wanted = as_pointer(wanted_type);
    const PointerType& thrown = as_pointer(thrown_type);
    if (!qualifies(wanted, thrown)) return false;
    void* const target = read_at<void*>(static_cast<const Byte*>(object));
    received = target;
    if (same_type(*wanted.pointee, *thrown.pointee)) return true;
    const Kind from = kind_of(*thrown.pointee);
    if (__builtin_strcmp(text_of((*wanted.pointee).name), "v") == 0) return from != Kind::function;
    if (is_class(from) && is_class(kind_of(*wanted.pointee))) {
        return find_base(*wanted.pointee, *thrown.pointee, static_cast<const Byte*>(target), received);
    }
    return qualifies_inside(wanted, thrown);
}

// nullptr thrown to a handler for a pointer to member receives a null of
// that type: -1 for data, two zero words for a function (Itanium C++ ABI 2.3).
constexpr i64 null_data_member = -1;
constexpr i64 null_member_function[2] = {0, 0};

} // namespace

const char* type_name(const ThrownType& type) noexcept {
    const char* const result = text_of((*static_cast<const TypeInfo*>(type.information)).name);
    return result;
}

bool clause_takes(const void* const clause, const uptr clause_image, const ThrownType& type, void* const object,
                  void*& received) noexcept {
    static_cast<void>(clause_image);
    const TypeInfo& wanted = *static_cast<const TypeInfo*>(clause);
    const TypeInfo& thrown = *static_cast<const TypeInfo*>(type.information);
    const Kind wanted_kind = kind_of(wanted);
    const Kind thrown_kind = kind_of(thrown);
    if (wanted_kind == Kind::pointer) {
        if (thrown_kind == Kind::pointer) return pointer_takes(wanted, thrown, object, received);
        received = nullptr;
        return __builtin_strcmp(text_of(thrown.name), "Dn") == 0;
    }
    if (wanted_kind == Kind::member_pointer) {
        const PointerType& to = as_pointer(wanted);
        if (thrown_kind == Kind::member_pointer) {
            const PointerType& from = as_pointer(thrown);
            received = object;
            return qualifies(to, from) && same_type(*to.pointee, *from.pointee) && same_type(*to.member_of, *from.member_of);
        }
        const bool to_function = kind_of(*to.pointee) == Kind::function;
        received = const_cast<i64*>(to_function ? &null_member_function[0] : &null_data_member);
        return __builtin_strcmp(text_of(thrown.name), "Dn") == 0;
    }
    if (is_class(wanted_kind) && is_class(thrown_kind)) {
        return find_base(wanted, thrown, static_cast<const Byte*>(object), received);
    }
    received = object;
    return same_type(wanted, thrown);
}

} // namespace stxlib::exceptions

#endif
